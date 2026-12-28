// The host Vulkan layer, headless: a frame presented into a 64x36 target at a
// 2:1 aspect must land letterboxed, with black bars above and below.
// Exit 77 (skipped) where there's no Vulkan 1.3 device.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include <SDL3/SDL.h>

#include "qilin/host/compute_limits.hpp"
#include "qilin/host/display.hpp"
#include "qilin/host/touch.hpp"
#include <limits>
#include "qilin/host/vulkan.hpp"

namespace {
PFN_vkUpdateDescriptorSets update_descriptors;
uint32_t descriptor_updates = 0, descriptors_written = 0;

VKAPI_ATTR void VKAPI_CALL count_descriptors(VkDevice device, uint32_t count, const VkWriteDescriptorSet* writes,
                                             uint32_t copies, const VkCopyDescriptorSet* copy_info) {
    ++descriptor_updates;
    descriptors_written += count;
    update_descriptors(device, count, writes, copies, copy_info);
}

PFN_vkCmdPushConstants push_constants;
float rcas_gain = 0;

VKAPI_ATTR void VKAPI_CALL capture_fsr_push(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages,
                                            uint32_t offset, uint32_t size, const void* values) {
    if (stages == VK_SHADER_STAGE_COMPUTE_BIT && offset == 0 && size == 20 * sizeof(uint32_t))
        rcas_gain = std::bit_cast<float>(static_cast<const uint32_t*>(values)[0]);
    push_constants(cmd, layout, stages, offset, size, values);
}

bool vulkan_13_device() {
    if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return false;
    volkLoadInstance(inst);
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(inst, &n, devs.data());
    bool ok = false;
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        ok |= p.apiVersion >= VK_API_VERSION_1_3;
    }
    vkDestroyInstance(inst, nullptr);
    return ok;
}

// The present mode: FIFO with vsync; without, immediate on a variable-refresh display (mailbox turns it off),
// else mailbox, else immediate, else FIFO.
int present_mode_test() {
    using qilin::host::present_mode;
    constexpr VkPresentModeKHR fifo = VK_PRESENT_MODE_FIFO_KHR, mailbox = VK_PRESENT_MODE_MAILBOX_KHR, immediate = VK_PRESENT_MODE_IMMEDIATE_KHR;
    int failures = 0;
    const auto expect = [&](const std::vector<VkPresentModeKHR>& offered, bool vsync, bool vrr, VkPresentModeKHR want, const char* what) {
        if (const VkPresentModeKHR got = present_mode(offered, vsync, vrr); got != want)
            std::printf("vktest: the present mode, %s: %d, not %d\n", what, int(got), int(want)), ++failures;
    };
    expect({fifo, mailbox, immediate}, true, false, fifo, "vsync");
    expect({fifo, mailbox, immediate}, true, true, fifo, "vsync, variable refresh");
    expect({fifo, mailbox, immediate}, false, false, mailbox, "no vsync");
    expect({fifo, mailbox, immediate}, false, true, immediate, "no vsync, variable refresh");
    expect({fifo, mailbox}, false, true, mailbox, "no vsync, variable refresh, no immediate");
    expect({fifo, immediate}, false, false, immediate, "no vsync, no mailbox");
    expect({fifo}, false, false, fifo, "FIFO alone");
    return failures;
}

// What a device lacks for a compute pass (compute_limits.hpp), and which Vulkan layers are other programs' overlays.
int limits_test() {
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) std::printf("vktest: %s\n", what), ++failures;
    };
    using qilin::host::compute_lacks;
    VkPhysicalDeviceLimits least{};  // what Vulkan promises
    least.maxPerStageDescriptorStorageImages = 4;
    least.maxComputeWorkGroupSize[0] = least.maxComputeWorkGroupSize[1] = 128, least.maxComputeWorkGroupSize[2] = 64;
    least.maxComputeWorkGroupInvocations = 128;
    const auto pass = [](uint32_t x, uint32_t y, uint32_t z, uint32_t capability) {
        return std::vector<uint32_t>{0x07230203, 0x10300, 0, 9, 0, 2u << 16 | 17, 1, 2u << 16 | 17, capability, 6u << 16 | 16, 1, 17, x, y, z};
    };
    expect(compute_lacks(pass(8, 8, 1, 1), 4, least, 0).empty(), "a small pass fits any device");
    expect(!compute_lacks(pass(8, 8, 1, 1), 5, least, 0).empty(), "too many storage images");
    expect(!compute_lacks(pass(256, 1, 1, 1), 1, least, 0).empty(), "a workgroup too wide");
    expect(!compute_lacks(pass(16, 16, 1, 1), 1, least, 0).empty(), "a workgroup too large in all");
    expect(!compute_lacks(pass(8, 8, 1, 63), 1, least, VK_SUBGROUP_FEATURE_BASIC_BIT).empty(), "no subgroup arithmetic");
    expect(compute_lacks(pass(8, 8, 1, 63), 1, least, VK_SUBGROUP_FEATURE_ARITHMETIC_BIT).empty(), "subgroup arithmetic");
    using qilin::host::Gpu;
    expect(Gpu::overlay_layer("VK_LAYER_VALVE_steam_overlay_64") && Gpu::overlay_layer("VK_LAYER_OBS_HOOK"), "overlays are told");
    expect(!Gpu::overlay_layer("VK_LAYER_KHRONOS_validation"), "the validation layer isn't one");
    return failures;
}

// A gamecontrollerdb.txt in the folder use_controller_db is given: SDL reads its lines as it starts
// (a controller it had no layout for then has this one); without one, nothing is read.
int controller_db_test() {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path dir = fs::temp_directory_path(ec) / "qilin-vktest-controller-db";
    dir += "-" + std::to_string(std::random_device{}());  // this run's own: runs at once can't share it
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::u8string u8 = (dir / "").u8string();  // (ending in its separator, as SDL_GetBasePath's)
    const std::string folder(u8.begin(), u8.end());
    int failures = 0;
    if (qilin::host::use_controller_db(folder.c_str())) std::puts("vktest: a folder without gamecontrollerdb.txt was taken"), ++failures;
    const char* const guid = "03000000ff0000007e51000000000000";
    std::ofstream(dir / "gamecontrollerdb.txt") << "# a test\n" << guid << ",Qilin Test Pad,a:b0,b:b1,x:b2,y:b3,platform:" << SDL_GetPlatform() << ",\n";
    if (!qilin::host::use_controller_db(folder.c_str())) std::puts("vktest: the folder's gamecontrollerdb.txt wasn't taken"), ++failures;
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        std::printf("vktest: SDL can't start its gamepads: %s\n", SDL_GetError());
        ++failures;
    } else {
        char* mapping = SDL_GetGamepadMappingForGUID(SDL_StringToGUID(guid));
        if (!mapping || !std::strstr(mapping, "Qilin Test Pad")) std::printf("vktest: the file's layout isn't SDL's: %s\n", mapping ? mapping : "none"), ++failures;
        SDL_free(mapping);
        SDL_Quit();
    }
    SDL_ResetHint(SDL_HINT_GAMECONTROLLERCONFIG_FILE);
    fs::remove_all(dir, ec);
    return failures;
}

// The mouse leaving the window points off the picture, past the edge it left by, wherever the
// picture is (filling the window, or pillarboxed in it), as mouse_moved maps it.
int mouse_off_window_test() {
    struct Case {
        float x, y, w, h, pic_x, pic_y, pic_w, pic_h;
        int edge;  // 0 left, 1 right, 2 top, 3 bottom
    };
    const Case cases[] = {
        {3, 300, 1280, 720, 0, 0, 1280, 720, 0},       {1279, 300, 1280, 720, 0, 0, 1280, 720, 1},
        {640, 1, 1280, 720, 0, 0, 1280, 720, 2},       {640, 718, 1280, 720, 0, 0, 1280, 720, 3},
        {1270, 360, 1280, 720, 160, 0, 960, 720, 1},   {5, 100, 1280, 720, 160, 0, 960, 720, 0},
        {-400, 300, 1280, 720, 0, 0, 1280, 720, 0},  // (dragged out: kept where it went)
    };
    int failures = 0;
    for (const Case& c : cases) {
        float x = c.x, y = c.y;
        qilin::host::mouse_off_window(x, y, c.w, c.h, c.pic_w, c.pic_h);
        const float px = (x - c.pic_x) / c.pic_w * 2 - 1, py = 1 - (y - c.pic_y) / c.pic_h * 2;  // (mouse_moved's)
        const float before_x = (c.x - c.pic_x) / c.pic_w * 2 - 1, before_y = 1 - (c.y - c.pic_y) / c.pic_h * 2;
        const bool ok = c.edge == 0   ? px < -1.4f && py == before_y && px <= before_x
                        : c.edge == 1 ? px > 1.4f && py == before_y
                        : c.edge == 2 ? py > 1.4f && px == before_x
                                      : py < -1.4f && px == before_x;
        if (!ok) std::printf("vktest: the mouse leaving from (%g,%g) points at (%g,%g)\n", double(c.x), double(c.y), double(px), double(py)), ++failures;
    }
    return failures;
}

// A leave seen as the window lost its focus (a click on another window) is reported at the first
// poll with the focus back, once; polls without the focus report nothing.
int mouse_report_test() {
    using qilin::host::mouse_report;
    bool kept = false;
    int failures = 0;
    const auto check = [&](bool got, bool want, const char* what) {
        if (got != want) std::printf("vktest: mouse_report %s: %d\n", what, int(got)), ++failures;
    };
    check(mouse_report(true, true, kept), true, "focused, moved");
    check(mouse_report(true, false, kept), false, "focused, still");
    check(mouse_report(false, true, kept), false, "unfocused, left");
    check(mouse_report(false, false, kept), false, "unfocused, still");
    check(mouse_report(true, false, kept), true, "focus back after a leave");
    check(mouse_report(true, false, kept), false, "the poll after that");
    return failures;
}

int native_touch_test() {
    using qilin::host::PrimaryTouch;
    using Event = PrimaryTouch::Event;
    PrimaryTouch touch;
    int failures = 0;
    const auto check = [&](bool want, float want_x = 0, float want_y = 0) {
        float x = 0, y = 0;
        const bool present = touch.position(x, y);
        if (present == want && (!present || (x == want_x && y == want_y))) return;
        std::printf("vktest: touch position was %d (%g, %g), wanted %d (%g, %g)\n",
                    present, double(x), double(y), want, double(want_x), double(want_y));
        ++failures;
    };
    touch.update(Event::down, 1, 2, 0.25f, 0.75f);
    touch.update(Event::down, 3, 2, 0.5f, 0.5f);
    touch.update(Event::motion, 3, 2, 0.5f, 0.5f);
    check(true, 0.25f, 0.75f);
    touch.update(Event::motion, 1, 2, 1.25f, 0.5f);
    check(true, 1.25f, 0.5f);
    touch.update(Event::up, 3, 2, 0, 0);
    touch.begin_poll();
    check(true, 1.25f, 0.5f);
    touch.update(Event::cancel, 1, 2, 0, 0);
    check(false);
    touch.update(Event::motion, 3, 2, 0.5f, 0.5f);
    check(false);
    touch.update(Event::down, 3, 4, 0.5f, 0.5f);
    touch.update(Event::up, 3, 4, 0.5f, 0.5f);
    check(true, 0.5f, 0.5f);
    touch.begin_poll();
    check(false);
    touch.update(Event::down, 3, 5, 0.5f, 0.5f);
    touch.clear();
    check(false);
    touch.update(Event::down, 3, 6, std::numeric_limits<float>::quiet_NaN(), 0.5f);
    check(false);
    return failures;
}

// Two identical controllers without serials (one family), at two USB ports: unplugged and plugged in
// again in the other order, each takes its own number back. An unknown or missing path does not
// take a known device's number. Another family at the same path still has its own numbers.
int controller_key_test() {
    using qilin::host::controller_key;
    std::map<std::string, std::string> last;
    std::vector<std::string> open;
    const auto plug = [&](const std::string& family, const char* path) {
        std::string key = controller_key(family, path, open, last);
        if (path && *path) last[key] = path;
        open.push_back(key);
        return key;
    };
    int failures = 0;
    const auto expect = [&](const std::string& got, const char* want, const char* what) {
        if (got != want) std::printf("vktest: controller keys: %s is %s, not %s\n", what, got.c_str(), want), ++failures;
    };
    {
        const std::map<std::string, std::string> known{{"model:n:previous:2", "HID#A"}};
        expect(controller_key("model:n:new", "HID#A", {}, known), "model:n:previous:2", "a renamed controller");
        expect(controller_key("model:s:serial", "HID#A", {}, known), "model:n:previous:2", "a serial that appeared");
        expect(controller_key("model:n:previous", "HID#B", {}, known), "model:n:previous:2", "the only one remembered, on a new port");
        expect(controller_key("model:n:previous", nullptr, {}, known), "model:n:previous:2", "the only one remembered, without a path");
        expect(controller_key("model:n:previous", "HID#B", {"model:n:previous:2"}, known), "model:n:previous:0",
               "a twin of the only one remembered, while it is connected");
#if defined(_WIN32)
        expect(controller_key("model:n:previous", "hid#a", {}, known), "model:n:previous:2", "different case in a Windows HID path");
#endif
    }
    expect(plug("pad", "usb1"), "pad:0", "the first");
    expect(plug("pad", "usb2"), "pad:1", "the second");
    open.clear();
    expect(plug("pad", "usb2"), "pad:1", "the second, back first");
    expect(plug("pad", "usb1"), "pad:0", "the first, back second");
    open.clear();
    expect(plug("pad", nullptr), "pad:2", "one without a path");
    expect(plug("pad", "usb3"), "pad:3", "one with an unfamiliar path");
    expect(plug("pad", "usb1"), "pad:0", "the first, with its number still available");
    expect(plug("other", "usb2"), "other:0", "another kind at the second's port");
    expect(plug("pa", "usb2"), "pa:0", "a kind whose name begins the other's");
    return failures;
}

// Every controller together: a real Wii Remote lying idle doesn't take the pointer and motion from a
// controller (or the mouse) in use; one in use does, the others' buttons counting too; alone, it always does.
int merge_test() {
    using qilin::host::MergingPad;
    constexpr uint64_t s = 1'000'000'000;
    int failures = 0;
    const auto expect = [&](const std::vector<MergingPad>& pads, uint64_t others, uint64_t now, int remote, bool leads, int motion,
                            const char* what) {
        const qilin::host::MergedControllers m = qilin::host::merge_controllers(pads, others, now);
        if (m.remote != remote || m.leads != leads || m.motion != motion)
            std::printf("vktest: merged controllers, %s: remote %d (%s), motion %d\n", what, m.remote, m.leads ? "played" : "idle", m.motion), ++failures;
    };
    expect({{true, 0, true}, {false, 3 * s, true}}, 0, 3 * s, 0, false, 1, "an idle remote and a pad in use");
    expect({{true, 1 * s, true}, {false, 10 * s, false}}, 0, 10 * s, 0, false, -1, "a remote idle 9 s and a pad in use");
    expect({{true, 10 * s, true}, {false, 2 * s, true}}, 0, 10 * s, 0, true, 0, "a remote in use and an idle pad");
    expect({{true, 9 * s, true}, {false, 10 * s, true}}, 0, 10 * s, 0, true, 0, "both in use");
    expect({{true, 0, true}, {false, 0, true}}, 0, 10 * s, 0, true, 0, "neither used yet");
    expect({{true, 0, true}}, 0, 10 * s, 0, true, 0, "a remote alone");
    expect({{true, 1 * s, true}}, 8 * s, 8 * s, 0, false, -1, "an idle remote and the mouse in use");
    expect({{false, 0, false}, {false, 0, true}}, 0, s, -1, false, 1, "no remote");
    expect({{true, 2 * s, true}, {true, 4 * s, true}}, 0, 10 * s, 1, true, 1, "two remotes: the one used last");
    // Times stamped within a poll, after the time it's merged at: the remote moved, then the mouse.
    expect({{true, 10 * s + 2000, true}, {false, 0, true}}, 10 * s + 3000, 10 * s, 0, true, 0, "the remote and the mouse in one poll");
    expect({{true, UINT64_MAX - 4000, true}, {false, 0, true}}, UINT64_MAX - 2000, UINT64_MAX - 3000,
           0, true, 0, "remote timestamps near the upper limit do not wrap");
    expect({{false, 2 * s, true}, {false, 2 * s, true}}, 0, 3 * s, -1, false, 0,
           "motion ties stay with the first controller");
    // Both used every poll: the remote plays every poll, whichever was stamped last.
    for (uint64_t t = 10 * s; t < 10 * s + 50'000'000; t += 16'000'000) {
        expect({{true, t, true}, {false, t, true}}, t, t, 0, true, 0, "both used each poll");
        expect({{true, t - 1000, true}, {false, t, true}}, t, t, 0, true, 0, "both used each poll, the pad stamped later");
    }
    // A remote at rest, with its sensors' noise, isn't in use; tipped or turned, it is.
    qilin::host::RemoteRest rest;
    const auto moving = [&](float ax, float ay, float az, float turn) {
        qilin::host::MotionReading r;
        r.accel[0] = ax, r.accel[1] = ay, r.accel[2] = az, r.gyro[1] = turn;
        return qilin::host::remote_moving(rest, r);
    };
    const bool malformed = moving(std::numeric_limits<float>::quiet_NaN(), 9.8f, 0, 0);
    const bool noise = moving(0, 9.8f, 0, 0.02f) || moving(0.3f, 9.6f, 0.2f, -0.03f) || moving(-0.3f, 10.0f, -0.2f, 0.01f);
    const bool tipped = moving(0, 9.8f, 0, 0) || moving(1.5f, 9.6f, 0, 0) || moving(3.0f, 9.3f, 0, 0);  // (slowly: a quarter of gravity all told)
    const bool turned = moving(3.0f, 9.3f, 0, 1.0f), still = moving(3.0f, 9.3f, 0.1f, 0.01f);
    if (malformed || noise || !tipped || !turned || still) std::printf("vktest: a remote at rest %s, tipped %s, turned %s, still again %s\n", noise ? "moves" : "doesn't move",
                                                          tipped ? "moves" : "doesn't move", turned ? "moves" : "doesn't move", still ? "moves" : "doesn't move"), ++failures;
    return failures;
}

// The window's pixel format: 8-bit UNORM where offered, a 10-bit UNORM one on a display offering only
// that and _SRGB formats (never an _SRGB one: the picture would be encoded twice, pale), the first otherwise.
int surface_format_test() {
    using F = VkSurfaceFormatKHR;
    constexpr VkColorSpaceKHR srgb = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, hdr = VK_COLOR_SPACE_HDR10_ST2084_EXT;
    int failures = 0;
    const auto expect = [&](const std::vector<F>& offered, VkFormat want, const char* what) {
        const F got = qilin::host::choose_surface_format(offered);
        if (got.format != want || (want != VK_FORMAT_UNDEFINED && got.colorSpace != srgb))
            std::printf("vktest: the window's format, %s: %d (colour space %d)\n", what, int(got.format), int(got.colorSpace)), ++failures;
    };
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_B8G8R8A8_UNORM, srgb}, {VK_FORMAT_A2B10G10R10_UNORM_PACK32, srgb}},
           VK_FORMAT_B8G8R8A8_UNORM, "8-bit among others");
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_A2B10G10R10_UNORM_PACK32, srgb}}, VK_FORMAT_A2B10G10R10_UNORM_PACK32,
           "10-bit and sRGB-encoded only");
    expect({{VK_FORMAT_A2B10G10R10_UNORM_PACK32, hdr}, {VK_FORMAT_R16G16B16A16_SFLOAT, srgb}}, VK_FORMAT_R16G16B16A16_SFLOAT,
           "HDR10's colour space and a float format");
    expect({{VK_FORMAT_B8G8R8A8_UNORM, hdr}, {VK_FORMAT_B8G8R8A8_UNORM, srgb}}, VK_FORMAT_B8G8R8A8_UNORM, "8-bit in two colour spaces");
    expect({{VK_FORMAT_B8G8R8A8_SRGB, srgb}, {VK_FORMAT_R16G16B16A16_SFLOAT, srgb}}, VK_FORMAT_R16G16B16A16_SFLOAT, "sRGB-encoded or float");
    expect({}, VK_FORMAT_UNDEFINED, "none");
    return failures;
}
}  // namespace

// Saving the pipelines into a folder that can't take them: told once, at the third failure in a row,
// then never tried again; a save that works in between starts the count again.
int save_failures_test() {
    qilin::host::SaveFailures s;
    int failures = 0;
    const bool told[] = {s.record(false), s.record(true), s.record(false), s.record(false), s.record(false), s.record(false), s.record(true)};
    const bool want[] = {false, false, false, false, true, false, false};
    for (size_t i = 0; i < std::size(told); ++i)
        if (told[i] != want[i]) std::printf("vktest: save %zu: told %d\n", i, int(told[i])), ++failures;
    if (!s.given_up()) std::puts("vktest: saving goes on after three failures in a row"), ++failures;
    return failures;
}

int main() {
    if (const int failures = controller_db_test() + present_mode_test() + limits_test() + save_failures_test() + mouse_off_window_test() + mouse_report_test() +
                             native_touch_test() + controller_key_test() + merge_test() + surface_format_test())
        return failures;
    if (!vulkan_13_device()) {
        std::puts("vktest: no Vulkan 1.3 device here: skipped");
        return std::getenv("QILIN_REQUIRE_GRAPHICS") ? 1 : 77;
    }
    qilin::host::Display::Options o;
    o.headless = true;
    o.width = 64;
    o.height = 36;
    qilin::host::Display d(o);
    int failures = 0;
    auto adapters = d.gpu().usable;
    std::ranges::sort(adapters);
    if (!std::ranges::binary_search(adapters, d.device_name()) || std::adjacent_find(adapters.begin(), adapters.end()) != adapters.end()) {
        std::puts("vktest: selectable graphics devices did not include the active device with a unique name");
        ++failures;
    }
    const auto unpresented = d.presented_picture_rect();
    if (unpresented.extent.width || unpresented.extent.height) {
        std::puts("vktest: input has no picture rectangle before a present");
        ++failures;
    }
    std::vector<uint8_t> frame(8 * 4 * 4);
    for (size_t i = 0; i < frame.size(); i += 4) frame[i] = 255, frame[i + 1] = 0, frame[i + 2] = 0, frame[i + 3] = 255;  // red
    d.present(8, 4, frame.data(), 2.0f, 4);  // 64x32 inside 64x36: bars of 2 rows
    const std::vector<uint8_t> px = d.read_back();
    auto at = [&](int x, int y) { return &px[static_cast<size_t>(y * 64 + x) * 4]; };
    const auto rect = d.presented_picture_rect();
    if (rect.offset.x != 0 || rect.offset.y != 2 || rect.extent.width != 64 || rect.extent.height != 32) {
        std::puts("vktest: input picture rectangle needs to match the actual bars");
        ++failures;
    }
    auto expect = [&](int x, int y, uint8_t r, const char* what) {
        if (at(x, y)[0] != r || at(x, y)[1] != 0 || at(x, y)[2] != 0) {
            std::printf("vktest: %s at (%d,%d) is %u,%u,%u\n", what, x, y, at(x, y)[0], at(x, y)[1], at(x, y)[2]);
            ++failures;
        }
    };
    expect(32, 0, 0, "the top bar");
    expect(32, 35, 0, "the bottom bar");
    expect(32, 18, 255, "the frame");
    expect(0, 2, 255, "the frame's corner");
    const std::span<const uint8_t> short_frame(frame.data(), frame.size() - 1);
    d.present(8, 4, short_frame, 2.0f, 4);
    const auto after_rejection = d.presented_picture_rect();
    if (d.read_back() != px || after_rejection.offset.y != rect.offset.y || after_rejection.extent.height != rect.extent.height) {
        std::puts("vktest: rejecting a short upload must preserve the previous picture and its viewport");
        ++failures;
    }
    frame[0] = 180;
    d.present(8, 4, std::span<const uint8_t>(frame), 2.0f, 4);
    const auto latest = d.read_back();
    if (latest[2 * 64 * 4] != 180 || d.read_back() != latest) {
        std::puts("vktest: a complete span uploads and repeated readbacks get the latest frame");
        ++failures;
    }
    d.present_again();
    if (d.read_back() != latest) {
        std::puts("vktest: drawing an already uploaded frame must preserve its pixels");
        ++failures;
    }
    d.present(8, 4, frame.data(), 2.0f, 4);
    const size_t samples_before_pause = d.frame_times().size();
    d.break_frame_interval();
    d.present(8, 4, frame.data(), 2.0f, 4);
    if (d.frame_times().size() != samples_before_pause) {
        std::puts("vktest: time spent paused must be excluded from the next frame interval");
        ++failures;
    }
    d.present(8, 4, frame.data(), 2.0f, 4);
    if (d.frame_times().size() != samples_before_pause + 1) {
        std::puts("vktest: measuring resumes after the first new frame");
        ++failures;
    }
    frame[0] = 255;

    // Fill the window: no bars.
    qilin::host::Picture pic;
    pic.scaling = qilin::host::Scaling::stretch;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> s = d.read_back();
        if (s[0] != 255 || s[(35 * 64 + 32) * 4] != 255) {
            std::puts("vktest: stretched, the picture doesn't reach the corners");
            ++failures;
        }
    }
    // Whole multiples: a 4-line, 2:1 picture is 8x4; 64x36 holds it 8 times (64x32), so it's
    // 64x32 again; with 6 lines (12x6), 5 times: 60x30, from (2,3).
    pic.scaling = qilin::host::Scaling::integer;
    d.set_picture(pic);
    d.present(8, 4, frame.data(), 2.0f, 6);
    {
        const auto integral = d.presented_picture_rect();
        if (integral.offset.x != 2 || integral.offset.y != 3 || integral.extent.width != 60 || integral.extent.height != 30) {
            std::puts("vktest: input viewport does not reflect integer scaling");
            ++failures;
        }
        const std::vector<uint8_t> s = d.read_back();
        auto red = [&](int x, int y) { return s[static_cast<size_t>(y * 64 + x) * 4] == 255; };
        if (red(1, 18) || !red(2, 18) || !red(61, 18) || red(62, 18) || red(32, 2) || !red(32, 3) || !red(32, 32) || red(32, 33)) {
            std::puts("vktest: whole multiples: the picture isn't at 60x30 from (2,3)");
            ++failures;
        }
    }
    // A CRT: mid grey on 4 raster lines into 36 rows (9 a line, enough for the
    // gaps to show): a line's centre is bright, the gap between two dark.
    // (Bright lines spread to nearly fill their gaps, as a tube's do.)
    pic.scaling = qilin::host::Scaling::stretch;
    pic.look = qilin::host::Look::crt;
    pic.scanlines = 2.0f;
    pic.mask = -1.0f;
    pic.sharpness = std::numeric_limits<float>::quiet_NaN();
    d.set_picture(pic);
    if (d.picture().scanlines != 1.0f || d.picture().mask != 0.0f ||
        d.picture().sharpness != qilin::host::Picture{}.sharpness) {
        std::puts("vktest: picture effect strengths must remain in the supported range");
        ++failures;
    }
    std::vector<uint8_t> grey(8 * 4 * 4, 128);
    d.present(8, 4, grey.data(), 2.0f, 4);
    {
        const std::vector<uint8_t> screen = d.read_back();
        auto g = [&](int y) { return int(screen[static_cast<size_t>(y * 64 + 32) * 4 + 1]); };
        // 36 rows, 9 a line: centres at 4.5, 13.5 ...; the gap at 9.
        // crt.frag's beams worked out by hand for grey 128: 148 at a centre, 103 in the gap.
        if (std::abs(g(4) - 148) > 3 || std::abs(g(13) - 148) > 3 || std::abs(g(9) - 103) > 3) {
            std::printf("vktest: CRT: line centre %d, gap %d, next centre %d\n", g(4), g(9), g(13));
            ++failures;
        }
    }
    // The player's own colours: worked out here by picture.hpp's numbers, shown by the GPU; at their defaults, exactly
    // the picture.
    {
        std::vector<uint8_t> flat(8 * 4 * 4);
        for (size_t i = 0; i < flat.size(); i += 4) flat[i] = 200, flat[i + 1] = 90, flat[i + 2] = 40, flat[i + 3] = 255;
        const auto shown = [&](const qilin::host::Picture& p) {
            d.set_picture(p);
            d.present(8, 4, flat.data(), 2.0f, 4);
            const std::vector<uint8_t> screen = d.read_back();
            const uint8_t* middle = &screen[(18 * 64 + 32) * 4];
            return std::array<int, 3>{middle[0], middle[1], middle[2]};
        };
        qilin::host::Picture own;
        own.scaling = qilin::host::Scaling::stretch;
        if (qilin::host::colours_of(own).own || shown(own) != std::array<int, 3>{200, 90, 40}) {
            std::puts("vktest: the default colours aren't the picture's own");
            ++failures;
        }
        for (int test = 0; test < 6; ++test) {
            qilin::host::Picture p = own;
            if (test == 0) p.brightness = 0.1f;
            if (test == 1) p.contrast = 1.4f, p.gamma = 1.5f;
            if (test == 2) p.saturation = 0;
            if (test >= 3) p.colour_aid = qilin::host::ColourAid(test - 2);
            const qilin::host::Colours c = qilin::host::colours_of(p);
            const std::array<int, 3> got = shown(p);
            for (size_t k = 0; k < 3; ++k) {
                const float x = (c.rows[k][0] * 200 + c.rows[k][1] * 90 + c.rows[k][2] * 40) / 255 + c.rows[k][3];
                const int want = int(std::lround(std::pow(std::clamp(x, 0.0f, 1.0f), c.power) * 255));
                if (std::abs(got[k] - want) > 1) {
                    std::printf("vktest: colours, case %d channel %d: %d where %d is right\n", test, int(k), got[k], want);
                    ++failures;
                }
            }
            if (test == 2 && (got[0] != got[1] || got[1] != got[2] || std::abs(got[0] - 110) > 1)) {
                std::printf("vktest: no saturation gives %d %d %d, not grey 110\n", got[0], got[1], got[2]);
                ++failures;
            }
            if (test >= 3)  // a grey is grey to every eye
                for (size_t k = 0; k < 3; ++k)
                    if (std::abs(c.rows[k][0] + c.rows[k][1] + c.rows[k][2] - 1) > 1e-4f) {
                        std::printf("vktest: colour aid %d tints greys\n", test - 2);
                        ++failures;
                    }
        }
        // Over the CRT look too.
        qilin::host::Picture tube = own;
        tube.look = qilin::host::Look::crt, tube.saturation = 0;
        const std::array<int, 3> grey_tube = [&] { tube.mask = 0; return shown(tube); }();
        if (grey_tube[0] != grey_tube[1] || grey_tube[1] != grey_tube[2]) {
            std::puts("vktest: the CRT look leaves the player's colours out");
            ++failures;
        }
        d.set_picture(own);
        d.present_again();
        const auto restored = d.read_back();
        const size_t middle = (18 * 64 + 32) * 4;
        if (restored.size() <= middle + 2 || restored[middle] != 200 || restored[middle + 1] != 90 || restored[middle + 2] != 40) {
            std::puts("vktest: resetting colours should update the picture without uploading it again");
            ++failures;
        }
    }
    // SMAA (from Billy Hatcher's test): a staircase edge (white where x > y) shown pixel for pixel.
    // Without it every pixel is black or white; with it the steps are blended and the flat areas are untouched.
    pic = qilin::host::Picture{};
    pic.scaling = qilin::host::Scaling::stretch;
    pic.smooth = false;
    std::vector<uint8_t> stairs(64 * 36 * 4, 255);
    for (int y = 0; y < 36; ++y)
        for (int x = 0; x < 64; ++x)
            if (x <= y)
                for (int c = 0; c < 3; ++c) stairs[static_cast<size_t>(y * 64 + x) * 4 + static_cast<size_t>(c)] = 0;
    const auto shades = [&](bool smaa, bool& flat_kept) {
        pic.smaa = smaa;
        d.set_picture(pic);
        d.present(64, 36, stairs.data(), 64.0f / 36.0f, 36);
        const std::vector<uint8_t> s = d.read_back();
        int between = 0;
        for (size_t i = 0; i < s.size(); i += 4) between += s[i] > 8 && s[i] < 247;
        flat_kept = s[(30 * 64 + 2) * 4] == 0 && s[(2 * 64 + 60) * 4] == 255;  // far below and far above the edge
        return between;
    };
    {
        bool flat_plain = false, flat_smaa = false;
        const int plain = shades(false, flat_plain), smoothed = shades(true, flat_smaa);
        if (plain != 0 || smoothed < 20 || !flat_plain || !flat_smaa) {
            std::printf("vktest: SMAA: %d blended pixels without it, %d with it (the flat areas %s)\n", plain, smoothed,
                        flat_plain && flat_smaa ? "kept" : "changed");
            ++failures;
        }
        // And once more without: the pass is really off again.
        if (shades(false, flat_plain) != 0) {
            std::puts("vktest: SMAA stays on after it's switched off");
            ++failures;
        }
    }
    // FSR 1: a 16x9 picture, black on the left half and white on the right, shown four times its
    // size. Flat areas stay as they are, and the edge is sharper than bilinear filtering leaves it.
    if (d.fsr_available()) {
        std::vector<uint8_t> halves(16 * 9 * 4, 255);
        for (int y = 0; y < 9; ++y)
            for (int x = 0; x < 8; ++x)
                for (int c = 0; c < 3; ++c) halves[static_cast<size_t>(y * 16 + x) * 4 + static_cast<size_t>(c)] = 0;
        const auto row = [&](bool fsr) {
            pic = qilin::host::Picture{};
            pic.scaling = qilin::host::Scaling::stretch;
            pic.fsr = fsr;
            pic.sharpness = 0.8f;
            d.set_picture(pic);
            d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
            const std::vector<uint8_t> s = d.read_back();
            std::vector<int> out(64);
            for (int x = 0; x < 64; ++x) out[static_cast<size_t>(x)] = s[static_cast<size_t>(18 * 64 + x) * 4];
            return out;
        };
        const std::vector<int> soft = row(false), sharp = row(true);
        // Bilinear: 32 and 223 a pixel and a half either side of the edge (x = 30, 33).
        const bool soft_ok = std::abs(soft[30] - 32) <= 3 && std::abs(soft[33] - 223) <= 3;
        const bool flat = sharp[4] == 0 && sharp[20] == 0 && sharp[44] == 255 && sharp[60] == 255;
        const bool sharper = sharp[30] + (255 - sharp[33]) < soft[30] + (255 - soft[33]) - 20;
        if (!soft_ok || !flat || !sharper) {
            std::printf("vktest: FSR: across the edge bilinear gives %d %d %d %d, FSR %d %d %d %d; flat areas %d %d %d %d\n", soft[30], soft[31],
                        soft[32], soft[33], sharp[30], sharp[31], sharp[32], sharp[33], sharp[4], sharp[20], sharp[44], sharp[60]);
            ++failures;
        }
        // At whole multiples FSR stands aside (the pixels are the point): exactly the plain picture.
        pic.scaling = qilin::host::Scaling::integer, pic.smooth = false, pic.fsr = false;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        const std::vector<uint8_t> whole = d.read_back();
        pic.fsr = true;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        if (d.read_back() != whole) {
            std::puts("vktest: FSR changes the picture at whole multiples");
            ++failures;
        }
        // Both together: the flat areas are still flat.
        pic.scaling = qilin::host::Scaling::stretch, pic.smaa = true, pic.fsr = true;
        d.set_picture(pic);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        const std::vector<uint8_t> both = d.read_back();
        if (both[(18 * 64 + 4) * 4] != 0 || both[(18 * 64 + 60) * 4] != 255) {
            std::puts("vktest: SMAA and FSR together: the flat areas changed");
            ++failures;
        }
        // The effect targets and their bindings survive a second frame at the same size.
        pic.sharpness = 0;
        d.set_picture(pic);
        push_constants = vkCmdPushConstants;
        vkCmdPushConstants = capture_fsr_push;
        update_descriptors = vkUpdateDescriptorSets;
        vkUpdateDescriptorSets = count_descriptors;
        for (size_t i = 0; i < halves.size(); i += 4)
            for (size_t c = 0; c < 3; ++c) halves[i + c] = uint8_t(255 - halves[i + c]);
        d.present(16, 9, halves.data(), 16.0f / 9.0f, 9);
        vkUpdateDescriptorSets = update_descriptors;
        vkCmdPushConstants = push_constants;
        if (std::abs(rcas_gain - 0.25f) > 0.001f) {
            std::puts("vktest: FSR should update RCAS when only sharpness changes");
            ++failures;
        }
        const std::vector<uint8_t> next = d.read_back();
        if (descriptor_updates != 2 || descriptors_written != 4 ||
            next[(18 * 64 + 4) * 4] != 255 || next[(18 * 64 + 60) * 4] != 0) {
            std::puts("vktest: SMAA and FSR should reuse target bindings while showing the new input");
            ++failures;
        }
    } else {
        std::puts("vktest: this device has no compute queue: FSR not checked");
    }
    // A window a pixel wide and a 4:1 picture: a quarter of a pixel high, it's still drawn (a pixel),
    // not given a viewport with no height.
    {
        qilin::host::Display::Options thin;
        thin.headless = true;
        thin.width = 1;
        thin.height = 36;
        qilin::host::Display t(thin);
        t.present(8, 4, frame.data(), 4.0f, 4);
        const std::vector<uint8_t> s = t.read_back();
        if (s.size() != 36 * 4 || s[17 * 4] != 255) {
            std::puts("vktest: a picture under a pixel high isn't shown in a window a pixel wide");
            ++failures;
        }
    }
    {
        // A display lets go of its device and waits for a card, here one that isn't there at the first look; a wait can be
        // ended; and after either the same display draws on a new device.
        using qilin::host::Display;
        const auto holds = [&](bool ok, const char* what) {
            if (!ok) std::printf("vktest: the wait for a card: %s\n", what), ++failures;
        };
#if defined(_WIN32)
        _putenv_s("QILIN_TEST_NO_CARD", "1");
#else
        setenv("QILIN_TEST_NO_CARD", "1", 1);
#endif
        Display::Options tiny;
        tiny.headless = true;
        tiny.width = 64, tiny.height = 36;
        Display w(tiny);
        const uint8_t white[4] = {255, 255, 255, 255};
        const auto draws = [&] {
            w.present(1, 1, white, 16.0f / 9.0f, 1);
            const std::vector<uint8_t> s = w.read_back();
            return s.size() == 64 * 36 * 4 && s[(18 * 64 + 32) * 4] == 255;
        };
        unsigned steps = 0, missing = 0;
        const auto end = w.wait_for_card([&](unsigned none_yet) {
            ++steps, missing = std::max(missing, none_yet);
            return true;
        });
        holds(end == Display::CardWait::Back && missing == 1 && steps > 5, "it goes on once there is one, having asked again");
        w.renew_device();
        holds(draws(), "a picture on the new device");
        holds(w.wait_for_card([](unsigned) { return false; }) == Display::CardWait::Closed, "it ends when it is told to");
        w.renew_device();
        holds(draws(), "and a picture after that");
    }
    {
        // An image no memory can hold is refused, and one that fits is made.
        const qilin::host::Gpu& g = d.gpu();
        qilin::host::Image small = qilin::host::Image::try_create(g, 16, 16, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
        if (!small.image) std::puts("vktest: a small image was refused"), ++failures;
        small.destroy(g);
        if (g.driver.empty()) std::puts("vktest: the driver isn't told"), ++failures;
    }
    std::printf("vktest: %s on %s\n", failures ? "FAILED" : "passed", d.device_name().c_str());
    // Saved pipeline cache data: the device's own fits; another device's or driver's (its cache
    // UUID), a cut-off header or none doesn't.
    {
        const qilin::host::Gpu& g = d.gpu();
        VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        VkPipelineCache cache;
        qilin::host::check(vkCreatePipelineCache(g.device, &ci, nullptr, &cache), "vkCreatePipelineCache");
        size_t n = 0;
        vkGetPipelineCacheData(g.device, cache, &n, nullptr);
        std::vector<uint8_t> own(n);
        vkGetPipelineCacheData(g.device, cache, &n, own.data());
        vkDestroyPipelineCache(g.device, cache, nullptr);
        std::vector<uint8_t> other = own, cut(own.begin(), own.begin() + std::min<size_t>(own.size(), 31));
        if (other.size() > 16) other[16] ^= 1;
        if (!g.pipeline_cache_fits(own.data(), own.size()) || g.pipeline_cache_fits(other.data(), other.size()) ||
            g.pipeline_cache_fits(cut.data(), cut.size()) || g.pipeline_cache_fits(nullptr, 0)) {
            std::puts("vktest: the pipeline cache's header isn't told apart");
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
