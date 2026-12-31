// Vulkan 1.3 device setup (vulkan.hpp).
#include "qilin/host/vulkan.hpp"
#include "qilin/host/device_fault.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/paths.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <utility>

#if defined(QILIN_IOS)
#include "qilin/host/ios.hpp"
#endif

#include "qilin/program_name.hpp"
#include "qilin/rt/long_frame.hpp"

namespace qilin::host {

#if defined(QILIN_IOS)
PFN_vkGetInstanceProcAddr moltenvk_loader();  // moltenvk.cpp
#endif

namespace {
std::atomic<void (*)(const char*)> g_fatal{nullptr};
}  // namespace

void set_fatal_handler(void (*handler)(const char* message)) { g_fatal.store(handler, std::memory_order_release); }

namespace {
std::atomic<void (*)(const char*)> g_log{nullptr};
}  // namespace

void set_log_handler(void (*handler)(const char* line)) { g_log.store(handler, std::memory_order_release); }

void note(const char* format, ...) {
    char brief[1024];
    va_list args, again;
    va_start(args, format);
    va_copy(again, args);
    const int length = std::vsnprintf(brief, sizeof brief, format, args);
    va_end(args);
    std::string text;
    if (length >= int(sizeof brief)) {
        text.resize(size_t(length));
        std::vsnprintf(text.data(), text.size() + 1, format, again);
    } else {
        text = length < 0 ? format : brief;
    }
    va_end(again);
    const auto handler = g_log.load(std::memory_order_acquire);
    if (!handler) {
        // In one write: Windows' C library writes to a redirected stderr a character at a time (4 ms for 800).
        text += '\n';
        std::fwrite(text.data(), 1, text.size(), stderr);
        return;
    }
    for (size_t at = 0; at <= text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        handler(text.substr(at, end - at).c_str());
        at = end + 1;
    }
}

void die(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (const auto handler = g_fatal.load(std::memory_order_acquire)) handler(text);  // (doesn't return)
    std::fprintf(stderr, "%s: %s\n", g_program_name, text);
    std::fflush(nullptr);
#if defined(QILIN_IOS)
    ios::show_fatal(text);  // before the game's own fatal path is set (the self test's display): nobody sees an app's stderr
#endif
    std::_Exit(70);
}

const char* result_name(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_INCOMPLETE: return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
    default: return "an unknown result";
    }
}

namespace {
thread_local bool t_throw_lost = false;
std::atomic<VkResult> g_lose_submit{VK_SUCCESS};
}  // namespace

bool throw_lost(bool on) { return std::exchange(t_throw_lost, on); }
void lose_next_submit(VkResult result) { g_lose_submit = result; }

void check(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return;
    if (r == VK_ERROR_DEVICE_LOST)
        if (const std::string why = device_fault::report(); !why.empty()) note("Vulkan: the device was lost (%s): %s", what, why.c_str());
    const DeviceLost lost{what, r};
    if (t_throw_lost) throw lost;
    die_of(lost);
}

void give_up_drawing(const char* call, const char* format, ...) {
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (t_throw_lost) throw DeviceLost{call, VK_ERROR_UNKNOWN, text};
    die("%s", text);
}

std::string describe(const DeviceLost& lost) {
    if (!lost.why.empty()) return lost.why;
    const VkResult r = lost.result;
    // What a player can do about the commonest: a driver that stopped is the driver's (or the
    // GPU's) failure, not something a restart of this program alone prevents next time.
    const char* hint = r == VK_ERROR_DEVICE_LOST
                           ? ": the graphics driver stopped or reset the GPU (a driver crash or timeout, the GPU removed, or "
                             "the PC woken from sleep with a driver that loses its devices). Start the game again; if it "
                             "happens again, update the graphics driver"
                       : r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY
                           ? ": out of memory (a lower render resolution in the settings, F1, needs less)"
                           : "";
    char text[1024];
    std::snprintf(text, sizeof text, "Vulkan: %s failed with %s (%d)%s", lost.call, result_name(r), static_cast<int>(r), hint);
    return text;
}

void die_of(const DeviceLost& lost) {
    t_throw_lost = false;
    die("%s", describe(lost).c_str());
}

namespace {
std::atomic<bool> g_software{false};  // the device in use is the processor (llvmpipe, SwiftShader)
}  // namespace

void fence_waited(unsigned seconds, const char* what) {
    constexpr unsigned kSaid = 5, kGiveUp = 30;
    if (seconds == kSaid) note("Vulkan: the GPU hasn't finished %s in %u s (still waiting)", what, kSaid);
    // (A software renderer isn't stuck, only slow: it gets there.)
    if (seconds >= kGiveUp && !g_software.load(std::memory_order_relaxed))
        give_up_drawing("vkWaitForFences", "Vulkan: the GPU hasn't finished %s in %u s: the graphics driver has hung, or a Vulkan layer of another "
            "program's (an overlay or recorder: Steam's, OBS's, RivaTuner's...; the log lists them) holds the GPU. "
            "Start the game again; if it happens again, close those programs or start the game with "
            "QILIN_VULKAN_LAYERS=off, and update the graphics driver",
            what, kGiveUp);
}

void wait_fence(VkDevice device, VkFence fence, const char* what) {
    // In one-second waits, counted (not the clock: a PC asleep part way through isn't the GPU's time).
    const rt::Waiting waiting(rt::WaitFor::gpu);
    for (unsigned waited = 0;;) {
        const VkResult r = vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000);
        if (r == VK_SUCCESS) {
            if (waited >= 5) note("Vulkan: the GPU finished %s after %u s", what, waited);
            return;
        }
        if (r != VK_TIMEOUT) check(r, what);
        fence_waited(++waited, what);
    }
}

void queue_submit(const Gpu& gpu, const VkSubmitInfo2& info, VkFence fence, const std::function<void()>& make_room) {
    constexpr int kTries = 60;  // 50 ms apart
    const rt::Waiting waiting(rt::WaitFor::driver, "(work handed to the graphics card)");
    if (g_lose_submit.load(std::memory_order_relaxed) != VK_SUCCESS) check(g_lose_submit.exchange(VK_SUCCESS), "vkQueueSubmit2 (a test)");
    VkResult r = vkQueueSubmit2(gpu.queue, 1, &info, fence);
    for (int k = 0; out_of_memory(r) && k < kTries; ++k) {
        if (!k) {
            // (It can be so at every frame for as long as another program holds the card's memory.)
            static std::atomic<int64_t> said{0};
            const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1;
            if (const int64_t before = said.load(); before == 0 || now - before >= 60) {
                said = now;
                note("Vulkan: %s has no memory for a frame's work just now: trying again for %d seconds (said once a minute). "
                     "Other programs may be using the graphics card's memory", gpu.name.c_str(), kTries / 20);
            }
            check(vkDeviceWaitIdle(gpu.device), "vkDeviceWaitIdle before a submission is tried again");
            if (make_room) make_room();
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        r = vkQueueSubmit2(gpu.queue, 1, &info, fence);
    }
    check(r, "vkQueueSubmit2");
}

namespace {

// Other programs' implicit layers: overlays, recorders and shader caches that load into every Vulkan program (by their
// names' starts, any case), and the switches their makers give to keep them out of one (older loaders don't know
// VK_LOADER_LAYERS_DISABLE). Steam's are in by Steam, OBS's and RivaTuner's by their installers, and so on.
constexpr const char* kOverlayLayers[] = {
    "VK_LAYER_VALVE_steam_overlay", "VK_LAYER_VALVE_steam_fossilize", "VK_LAYER_OBS_HOOK",        "VK_LAYER_RTSS",
    "VK_LAYER_OW_OVERLAY",          "VK_LAYER_OW_OBS_HOOK",           "VK_LAYER_bandicam_helper", "VK_LAYER_reshade",
    "VK_LAYER_EOS_Overlay",         "VK_LAYER_MANGOHUD_overlay",
};
constexpr const char* kOverlaySwitches[] = {
    "DISABLE_VK_LAYER_VALVE_steam_overlay_1", "DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "DISABLE_VULKAN_OBS_CAPTURE",
    "DISABLE_RTSS_LAYER", "DISABLE_MANGOHUD",
};
bool g_overlays_left_out = false;

void set_environment(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);  // (the C library's copy and the process's, which the loader reads)
#else
    setenv(name, value, 1);
#endif
}

bool has_extension(std::span<const VkExtensionProperties> extensions, const char* name) {
    for (const auto& e : extensions)
        if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

std::vector<VkExtensionProperties> device_extensions(VkPhysicalDevice device) {
    std::vector<VkExtensionProperties> extensions;
    check(detail::enumerate(extensions, [&](uint32_t* count, VkExtensionProperties* entries) {
        return vkEnumerateDeviceExtensionProperties(device, nullptr, count, entries);
    }), "vkEnumerateDeviceExtensionProperties");
    return extensions;
}

// Why a device whose driver is older than Vulkan 1.3 can't be used, with the version it has and what is missing.
std::string older_than_1_3(VkPhysicalDevice device, uint32_t version) {
    std::string why = "its driver has Vulkan " + std::to_string(VK_API_VERSION_MAJOR(version)) + "." +
                      std::to_string(VK_API_VERSION_MINOR(version)) + "." + std::to_string(VK_API_VERSION_PATCH(version)) +
                      ", older than 1.3";
    std::vector<VkExtensionProperties> extensions;
    if (detail::enumerate(extensions, [&](uint32_t* count, VkExtensionProperties* entries) {
            return vkEnumerateDeviceExtensionProperties(device, nullptr, count, entries);
        }) != VK_SUCCESS)
        return why;
    std::string missing;
    for (const char* name : {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                             VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME})
        if (!has_extension(extensions, name)) missing += (missing.empty() ? "" : ", ") + std::string(name);
    if (!missing.empty()) why += " and without " + missing;
    return why;
}

std::string g_preferred;
unsigned g_refuse_for_test = 0;

// One device that could draw, and what choosing it took.
struct Candidate {
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties{};
    std::string name;
    std::vector<VkExtensionProperties> extensions;
    int score = 0;
};

// Its device made, with the optional features it has (into `g`, whose instance is set).
VkResult open_device(Gpu& g, const std::vector<VkExtensionProperties>& selected_extensions, bool want_swapchain, bool surface_maintenance);

// The driver as its maker numbers it ("NVIDIA 566.36"), the Vulkan it gives, and the loader's.
std::string driver_text(VkPhysicalDevice physical, const VkPhysicalDeviceProperties& properties) {
    VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
    vkGetPhysicalDeviceProperties2(physical, &p2);
    const uint32_t api = properties.apiVersion, loader = volkGetInstanceVersion();
    // The names are the driver's own (up to 256 bytes each): no fixed buffer to cut them short.
    std::string text = dp.driverName[0] ? std::string(dp.driverName) : std::string("a driver");
    if (dp.driverInfo[0]) text += std::string(" ") + dp.driverInfo;
    char numbers[128];
    std::snprintf(numbers, sizeof numbers, " (driver version %#x), Vulkan %u.%u.%u, loader %u.%u.%u", unsigned(properties.driverVersion),
                  unsigned(VK_API_VERSION_MAJOR(api)), unsigned(VK_API_VERSION_MINOR(api)), unsigned(VK_API_VERSION_PATCH(api)),
                  unsigned(VK_API_VERSION_MAJOR(loader)), unsigned(VK_API_VERSION_MINOR(loader)), unsigned(VK_API_VERSION_PATCH(loader)));
    return text + numbers;
}

}  // namespace

void Gpu::prefer(const std::string& name) { g_preferred = name; }
void Gpu::refuse_devices_for_test(unsigned count) { g_refuse_for_test = count; }

bool Gpu::overlay_layer(const std::string& name) {
    for (const char* start : kOverlayLayers) {
        const size_t n = std::strlen(start);
        if (name.size() < n) continue;
        bool same = true;
        for (size_t i = 0; i < n && same; ++i)
            same = std::tolower(static_cast<unsigned char>(name[i])) == std::tolower(static_cast<unsigned char>(start[i]));
        if (same) return true;
    }
    return false;
}

void Gpu::leave_out_overlays() {
    // The loader's filter (1.3.234 and later): each name's start with a star after it, added to what is set already.
    std::string filter;
    if (const char* set = std::getenv("VK_LOADER_LAYERS_DISABLE"); set && *set) filter = set;
    for (const char* start : kOverlayLayers) {
        if (!filter.empty()) filter += ',';
        filter += start;
        filter += '*';
    }
    set_environment("VK_LOADER_LAYERS_DISABLE", filter.c_str());
    for (const char* name : kOverlaySwitches) set_environment(name, "1");
    g_overlays_left_out = true;
}

bool Gpu::overlays_left_out() { return g_overlays_left_out; }


namespace {
// What a player does about a missing or old Vulkan, on this system: what it comes from differs.
const char* driver_advice() {
#if defined(_WIN32)
    return "Install the newest driver for your graphics card from NVIDIA's, AMD's or Intel's website (the one that Windows installs by "
           "itself may come without Vulkan), then start the PC again. A card or processor without Vulkan 1.3 can't run the game.";
#elif defined(QILIN_ANDROID)
    return "Install the newest system update for this device. One without Vulkan 1.3 can't run the game.";
#elif defined(__APPLE__)
    return "MoltenVK, which draws on the Mac's Metal, comes with the app: download the app again, and install the newest macOS that "
           "this Mac takes.";
#else
    return "Install your distribution's Vulkan loader (vulkan-loader, vulkan-icd-loader or libvulkan1) and its driver for your graphics "
           "card, in its newest version (mesa-vulkan-drivers, vulkan-radeon, vulkan-intel, or NVIDIA's own), then log in again. If the "
           "card is missing from the list, your account may not use it: it needs the groups video and render. A card without Vulkan 1.3 "
           "can't run the game.";
#endif
}
}  // namespace

Gpu Gpu::create(std::span<const char* const> instance_extensions, bool want_swapchain,
                VkSurfaceKHR (*make_surface)(VkInstance, void*), void* surface_arg, VkSurfaceKHR* surface_out) {
#if defined(QILIN_IOS)
    volkInitializeCustom(moltenvk_loader());  // linked in: nothing to look for
#else
    if (volkInitialize() != VK_SUCCESS)
        die("no Vulkan loader was found: %s", driver_advice());
#endif
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        die("the Vulkan loader is older than 1.3: %s", driver_advice());

    Gpu g;
    // The layers the loader offers, for the log: another program's implicit layer comes into the game unasked, and one
    // that misbehaves can stop it starting with nothing said.
    {
        std::vector<VkLayerProperties> there;
        if (detail::enumerate(there, [](uint32_t* count, VkLayerProperties* entries) {
                return vkEnumerateInstanceLayerProperties(count, entries);
            }) == VK_SUCCESS)
            for (const VkLayerProperties& l : there)
                g.layers.push_back(std::string(l.layerName) + " (" + l.description +
                                   (overlay_layer(l.layerName) ? "; another program's overlay or recorder" : "") + ")");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = app_title();  // this game's title (set_app), as drivers and tools see it
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<const char*> ext(instance_extensions.begin(), instance_extensions.end());
    // What the instance offers: a missing extension is named, not a bare
    // VK_ERROR_EXTENSION_NOT_PRESENT.
    std::vector<VkExtensionProperties> offered;
    check(detail::enumerate(offered, [](uint32_t* count, VkExtensionProperties* entries) {
        return vkEnumerateInstanceExtensionProperties(nullptr, count, entries);
    }), "vkEnumerateInstanceExtensionProperties");
    const auto offers = [&](const char* name) { return has_extension(offered, name); };
#if defined(QILIN_IOS)
    for (const char* name : ext)
        if (!offers(name)) die("Vulkan: the instance has no %s, which the window needs", name);
#endif
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
#if defined(__APPLE__) || defined(QILIN_IOS)
    // Discover portability devices when the loader exposes this extension.
    if (offers(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        ext.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    // What VK_EXT_swapchain_maintenance1 (Gpu::present_fences) needs of the instance, where it's offered.
    // QILIN_NO_PRESENT_FENCES=1 leaves it off (a driver that misbehaves with it).
    bool surface_maintenance = false;
    if (const char* off = std::getenv("QILIN_NO_PRESENT_FENCES"); want_swapchain && !(off && *off && *off != '0')) {
        surface_maintenance = offers(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) && offers(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
        if (surface_maintenance)
            for (const char* name : {VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME})
                if (std::none_of(ext.begin(), ext.end(), [&](const char* e) { return std::strcmp(e, name) == 0; })) ext.push_back(name);
    }
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(ext.size());
    ici.ppEnabledExtensionNames = ext.data();
    check(vkCreateInstance(&ici, nullptr, &g.instance), "vkCreateInstance");
    volkLoadInstance(g.instance);

    VkSurfaceKHR surface = VK_NULL_HANDLE;
    if (make_surface) {
        surface = make_surface(g.instance, surface_arg);
        if (surface_out) *surface_out = surface;
    }

    // The first device with Vulkan 1.3, the required features, and one queue
    // for graphics, compute and window presentation. Prefer a discrete GPU.
    std::vector<VkPhysicalDevice> devices;
    check(detail::enumerate(devices, [&](uint32_t* count, VkPhysicalDevice* entries) {
        return vkEnumeratePhysicalDevices(g.instance, count, entries);
    }), "vkEnumeratePhysicalDevices");
    std::vector<VkPhysicalDeviceProperties> properties(devices.size());
    std::vector<std::string> names;
    names.reserve(devices.size());
    for (size_t i = 0; i < devices.size(); ++i) {
        vkGetPhysicalDeviceProperties(devices[i], &properties[i]);
        names.emplace_back(properties[i].deviceName);
    }
    number_display_names(names, "Graphics device");
    std::vector<Candidate> candidates;
    std::string rejected;
    for (size_t i = 0; i < devices.size(); ++i) {
        const auto pd = devices[i];
        const auto& p = properties[i];
        auto reject = [&](const char* why) {
            rejected += "\n  " + names[i] + ": " + why;
        };
        if (p.apiVersion < VK_API_VERSION_1_3) {
            reject(older_than_1_3(pd, p.apiVersion).c_str());
            continue;
        }
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        if (const char* missing = detail::missing_vulkan13_feature(f13)) {
            reject((std::string("no ") + missing).c_str());
            continue;
        }
        auto candidate_extensions = want_swapchain ? device_extensions(pd) : std::vector<VkExtensionProperties>{};
        if (want_swapchain && !has_extension(candidate_extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            reject("no swapchain");
            continue;
        }
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qs.data());
        int family = -1;
        for (uint32_t queue = 0; queue < qn && family < 0; ++queue) {
            if (!qs[queue].queueCount || (qs[queue].queueFlags & detail::kGraphicsCompute) != detail::kGraphicsCompute)
                continue;
            // A family the query fails for (a lost surface, a driver's error) can't be shown to.
            VkBool32 present = surface ? VK_FALSE : VK_TRUE;
            if (surface && vkGetPhysicalDeviceSurfaceSupportKHR(pd, queue, surface, &present) != VK_SUCCESS) present = VK_FALSE;
            if (present) family = static_cast<int>(queue);
        }
        if (family < 0) {
            reject(surface ? "no queue for graphics, compute and presentation" : "no queue for graphics and compute");
            continue;
        }
        g.usable.push_back(names[i]);
        const int score = g_preferred == names[i]                                   ? 11
                          : !g_preferred.empty() && g_preferred == p.deviceName     ? 10
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU    ? 3
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU  ? 2
                          // (A software renderer last: llvmpipe or SwiftShader listed before a virtual machine's GPU
                          // was chosen, at a few frames a second.)
                          : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0
                                                                        : 1;
        candidates.push_back({pd, static_cast<uint32_t>(family), p, names[i], std::move(candidate_extensions), score});
    }
    // The best first; of equals, the one listed first. One whose driver won't start is passed over for the next.
    std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
    for (const Candidate& c : candidates) {
        Gpu tried = g;
        tried.physical = c.physical;
        tried.family = c.family;
        tried.properties = c.properties;
        tried.name = c.name;
        VkResult opened = VK_ERROR_INITIALIZATION_FAILED;
        if (g_refuse_for_test) --g_refuse_for_test;
        else opened = open_device(tried, want_swapchain ? c.extensions : device_extensions(c.physical), want_swapchain, surface_maintenance);
        if (opened == VK_SUCCESS) {
            g = std::move(tried);
            break;
        }
        const std::string why = std::string("its driver won't start (vkCreateDevice: ") + result_name(opened) + ")";
        note("Vulkan: %s can't be used: %s", c.name.c_str(), why.c_str());
        rejected += "\n  " + c.name + ": " + why;
        g.usable.erase(std::remove(g.usable.begin(), g.usable.end(), c.name), g.usable.end());
    }
    if (!g.device)
        die("no GPU here has what the renderer needs (Vulkan 1.3 with dynamic rendering and synchronization2)%s\n%s",
            rejected.empty() ? ": no Vulkan devices at all" : rejected.c_str(), driver_advice());
    g.driver = driver_text(g.physical, g.properties);
    g_software = g.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    if (g_software)
        note("Vulkan: %s is a software renderer: the processor draws everything, slowly. The graphics card's own Vulkan 1.3 driver is missing", g.name.c_str());
    if (!g_preferred.empty() && g.name != g_preferred && g.properties.deviceName != g_preferred) {
        // Why, when it is here but can't be used.
        const std::string prefix = "\n  " + g_preferred + ": ";
        if (const size_t at = rejected.find(prefix); at != std::string::npos) {
            const size_t end = rejected.find('\n', at + 1);
            const size_t from = at + prefix.size();
            g.preferred_why = "can't be used: " + rejected.substr(from, end == std::string::npos ? std::string::npos : end - from);
        } else {
            g.preferred_why = "isn't connected";
        }
        note("the settings' graphics device \"%s\" %s; using %s", g_preferred.c_str(), g.preferred_why.c_str(), g.name.c_str());
    }
    return g;
}

bool Gpu::card_there() {
    static int refused = [] {
        const char* const n = std::getenv("QILIN_TEST_NO_CARD");
        return n ? std::atoi(n) : 0;
    }();
    if (refused > 0) return --refused, false;
#if defined(QILIN_IOS)
    volkInitializeCustom(moltenvk_loader());
#else
    if (volkInitialize() != VK_SUCCESS) return false;
#endif
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
#if defined(__APPLE__) || defined(QILIN_IOS)
    std::vector<VkExtensionProperties> offered;
    if (detail::enumerate(offered, [](uint32_t* count, VkExtensionProperties* entries) {
            return vkEnumerateInstanceExtensionProperties(nullptr, count, entries);
        }) != VK_SUCCESS) return false;
    const char* const portability = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
    if (has_extension(offered, portability)) {
        ici.enabledExtensionCount = 1, ici.ppEnabledExtensionNames = &portability;
        ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    const auto get = [&](const char* name) { return vkGetInstanceProcAddr(instance, name); };
    const auto list = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get("vkEnumeratePhysicalDevices"));
    const auto ask = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get("vkGetPhysicalDeviceProperties"));
    const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get("vkDestroyInstance"));
    bool there = false;
    std::vector<VkPhysicalDevice> devices;
    if (list && ask && detail::enumerate(devices, [&](uint32_t* n, VkPhysicalDevice* entries) { return list(instance, n, entries); }) == VK_SUCCESS)
        for (const VkPhysicalDevice d : devices) {
            VkPhysicalDeviceProperties p;
            ask(d, &p);
            there = there || (p.apiVersion >= VK_API_VERSION_1_3 &&
                              (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU || g_software.load(std::memory_order_relaxed)));
        }
    if (destroy) destroy(instance, nullptr);
    return there;
}

namespace {
VkResult open_device(Gpu& g, const std::vector<VkExtensionProperties>& selected_extensions, bool want_swapchain, bool surface_maintenance) {
    vkGetPhysicalDeviceMemoryProperties(g.physical, &g.memory);

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    // What `discard` becomes in shaders built for Vulkan 1.3. Every 1.3 device has it, but it has to
    // be asked for.
    f13.shaderTerminateInvocation = VK_TRUE;
    for (const auto& feature : detail::kRequiredVulkan13Features) f13.*feature.flag = VK_TRUE;
    // The shaders' discard is SPIR-V's demote to a helper invocation (glslang's for Vulkan 1.3): a
    // feature every 1.3 device has, but one to enable (VUID-VkShaderModuleCreateInfo-pCode-08740).
    {
        VkPhysicalDeviceVulkan13Features has13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has13};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        f13.shaderDemoteToHelperInvocation = has13.shaderDemoteToHelperInvocation;
    }
    // Optional features: on where the device has them.
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(g.physical, &have);
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    f2.features.logicOp = have.logicOp;
    f2.features.wideLines = have.wideLines;
    f2.features.largePoints = have.largePoints;
    f2.features.depthClamp = have.depthClamp;
    // The polygon offset's clamp (NVN's SetPolygonOffsetClamp, which agl sets): without the feature only 0 is valid
    // (VUID-vkCmdSetDepthBias-depthBiasClamp-00790).
    f2.features.depthBiasClamp = have.depthBiasClamp;
    f2.features.samplerAnisotropy = have.samplerAnisotropy;
    // Compressed textures the device samples as they are (the rest are decoded at upload).
    f2.features.textureCompressionBC = have.textureCompressionBC;
    f2.features.textureCompressionASTC_LDR = have.textureCompressionASTC_LDR;
    // What translated console shaders and their draws use: geometry shaders, point and line polygon modes, shader
    // stores outside compute, per-target blend states, storage images without a declared format.
    f2.features.geometryShader = have.geometryShader;
    f2.features.fillModeNonSolid = have.fillModeNonSolid;
    f2.features.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    f2.features.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    f2.features.independentBlend = have.independentBlend;
    // Also theirs: gl_PerVertex's clip and cull distances, which every translated vertex shader declares (the
    // ClipDistance and CullDistance capabilities, VUID-VkShaderModuleCreateInfo-pCode-08740 without these), the
    // console's second-source blend factors (SRC1_*: dualSrcBlend) and cube-map arrays.
    f2.features.shaderClipDistance = have.shaderClipDistance;
    f2.features.shaderCullDistance = have.shaderCullDistance;
    f2.features.dualSrcBlend = have.dualSrcBlend;
    f2.features.imageCubeArray = have.imageCubeArray;
    f2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    f2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    f2.features.shaderStorageImageExtendedFormats = have.shaderStorageImageExtendedFormats;
    g.fsr3_storage_images = have.shaderStorageImageReadWithoutFormat && have.shaderStorageImageWriteWithoutFormat &&
                            have.shaderStorageImageExtendedFormats;
    // Texture gathers with an offset (textureGatherOffset), which translated shaders declare.
    f2.features.shaderImageGatherExtended = have.shaderImageGatherExtended;
    if (const char* v = std::getenv("TOAD_VK_STATISTICS"); v && *v == '1')  // (toad_replay_bench --count)
        f2.features.pipelineStatisticsQuery = have.pipelineStatisticsQuery;
    if (!have.shaderImageGatherExtended)
        note("the graphics device has no shaderImageGatherExtended: gathers with offsets may draw wrongly");
    // The vertex shaders' draw parameters (gl_BaseVertex, gl_BaseInstance, gl_DrawID), which translated shaders declare.
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    {
        VkPhysicalDeviceVulkan11Features has11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has11};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        f11.shaderDrawParameters = has11.shaderDrawParameters;
        if (!has11.shaderDrawParameters)
            note("the graphics device has no shaderDrawParameters: shaders that use draw parameters may draw wrongly");
        f11.pNext = f13.pNext;
        f13.pNext = &f11;  // into the device's feature chain
    }
    // Mirror once then clamp (the console's MIRROR_CLAMP wrap modes): a Vulkan 1.2 feature nearly every device has.
    // Without it such textures are mirrored over and over (repeated copies where the game wants one).
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    {
        VkPhysicalDeviceVulkan12Features has12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &has12};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        f12.samplerMirrorClampToEdge = has12.samplerMirrorClampToEdge;
        g.mirror_clamp_to_edge = has12.samplerMirrorClampToEdge == VK_TRUE;
        // Minimum and maximum filtering (NVN's MIN and MAX sampler reductions), another 1.2 feature.
        f12.samplerFilterMinmax = has12.samplerFilterMinmax;
        g.sampler_minmax = has12.samplerFilterMinmax == VK_TRUE;
        f12.pNext = f13.pNext;
        f13.pNext = &f12;
    }
    g.geometry_shader = have.geometryShader;
    g.fill_mode_non_solid = g.point_polygons = have.fillModeNonSolid;  // (a portability device's points: below)
    g.vertex_stores = have.vertexPipelineStoresAndAtomics;
    g.fragment_stores = have.fragmentStoresAndAtomics;
    g.independent_blend = have.independentBlend;
    g.bc = have.textureCompressionBC;
    g.astc_ldr = have.textureCompressionASTC_LDR;
    if (have.samplerAnisotropy) g.max_anisotropy = g.properties.limits.maxSamplerAnisotropy;
    g.logic_op = have.logicOp;
    g.wide_lines = have.wideLines;
    g.depth_bias_clamp = have.depthBiasClamp;
    g.large_points = have.largePoints;
    g.depth_clamp = have.depthClamp;
    if (g.wide_lines) g.max_line_width = g.properties.limits.lineWidthRange[1];
    if (g.large_points) g.max_point_size = g.properties.limits.pointSizeRange[1];
    std::vector<const char*> dext;
    if (want_swapchain) dext.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    // Optional: waiting for a frame to reach the screen (see Gpu::present_wait).
    // QILIN_NO_PRESENT_WAIT=1 leaves it off (a driver that misbehaves with it).
    VkPhysicalDevicePresentIdFeaturesKHR fid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    VkPhysicalDevicePresentWaitFeaturesKHR fwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    {
        const char* off = std::getenv("QILIN_NO_PRESENT_WAIT");
        if (want_swapchain && !(off && *off && *off != '0') && has_extension(selected_extensions, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
            has_extension(selected_extensions, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
            fid.pNext = &fwait;
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fid};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (fid.presentId && fwait.presentWait) {
                g.present_wait = true;
                dext.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
                dext.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
                fwait.pNext = f13.pNext;
                f13.pNext = &fid;  // into the device's feature chain
            }
        }
    }
    // Optional: a fence for each present (see Gpu::present_fences).
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT fsm1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    if (surface_maintenance && has_extension(selected_extensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fsm1};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (fsm1.swapchainMaintenance1) {
            g.present_fences = true;
            dext.push_back(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
            fsm1.pNext = f13.pNext;
            f13.pNext = &fsm1;
        }
    }
    // Optional: clip space depth -1..1 (see Gpu::depth_clip_control).
    VkPhysicalDeviceDepthClipControlFeaturesEXT fdcc{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    if (has_extension(selected_extensions, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fdcc};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (fdcc.depthClipControl) {
            g.depth_clip_control = true;
            dext.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
            fdcc.pNext = f13.pNext;
            f13.pNext = &fdcc;
        }
    }
    // QILIN_NO_<name>=1 (anything but 0) leaves an optional feature off (a driver that misbehaves with it).
    const auto turned_off = [](const char* name) {
        const char* v = std::getenv(name);
        return v && *v && *v != '0';
    };
    // Optional: state set per draw instead of compiled into each pipeline (see Gpu::dynamic_blend and the ones after
    // it). QILIN_NO_DYNAMIC_STATE3=1 leaves VK_EXT_extended_dynamic_state3 off, QILIN_NO_DYNAMIC_BLEND=1 its blend and
    // logic op states only.
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT feds3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT feds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    if (!turned_off("QILIN_NO_DYNAMIC_STATE3") && has_extension(selected_extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
        const bool has2 = has_extension(selected_extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
        VkPhysicalDeviceExtendedDynamicState3FeaturesEXT have3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
        VkPhysicalDeviceExtendedDynamicState2FeaturesEXT have2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
        have3.pNext = has2 ? &have2 : nullptr;
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have3};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        VkPhysicalDeviceExtendedDynamicState3PropertiesEXT props3{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props3};
        vkGetPhysicalDeviceProperties2(g.physical, &p2);
        // Enable only what's used.
        if (!turned_off("QILIN_NO_DYNAMIC_BLEND") && have3.extendedDynamicState3ColorBlendEnable &&
            have3.extendedDynamicState3ColorBlendEquation && have3.extendedDynamicState3ColorWriteMask) {
            g.dynamic_blend = true;
            feds3.extendedDynamicState3ColorBlendEnable = feds3.extendedDynamicState3ColorBlendEquation =
                feds3.extendedDynamicState3ColorWriteMask = VK_TRUE;
            if (g.logic_op && has2 && have2.extendedDynamicState2LogicOp && have3.extendedDynamicState3LogicOpEnable) {
                g.dynamic_logic = true;
                feds3.extendedDynamicState3LogicOpEnable = VK_TRUE;
                feds2.extendedDynamicState2LogicOp = VK_TRUE;
            }
        }
        if (g.fill_mode_non_solid && have3.extendedDynamicState3PolygonMode) {
            feds3.extendedDynamicState3PolygonMode = VK_TRUE;
            g.dynamic_polygon_mode = true;
        }
        if (have3.extendedDynamicState3AlphaToCoverageEnable) {
            feds3.extendedDynamicState3AlphaToCoverageEnable = VK_TRUE;
            g.dynamic_alpha_to_coverage = true;
        }
        if (g.depth_clip_control && have3.extendedDynamicState3DepthClipNegativeOneToOne) {
            feds3.extendedDynamicState3DepthClipNegativeOneToOne = VK_TRUE;
            g.dynamic_clip_negative_one = true;
        }
        if (g.dynamic_blend || g.dynamic_polygon_mode || g.dynamic_alpha_to_coverage || g.dynamic_clip_negative_one) {
            g.dynamic_topology_unrestricted = props3.dynamicPrimitiveTopologyUnrestricted;
            dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            if (g.dynamic_logic) {
                dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
                feds2.pNext = f13.pNext;
                feds3.pNext = &feds2;
            } else {
                feds3.pNext = f13.pNext;
            }
            f13.pNext = &feds3;
        }
    }
    // Optional: the vertex layout set per draw (see Gpu::dynamic_vertex_input).
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT fvid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    if (!turned_off("QILIN_NO_VERTEX_INPUT_DYNAMIC") &&
        has_extension(selected_extensions, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fvid};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (fvid.vertexInputDynamicState) {
            g.dynamic_vertex_input = true;
            dext.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
            fvid.pNext = f13.pNext;
            f13.pNext = &fvid;
        }
    }
    // Optional: pipelines linked from parts (see Gpu::graphics_pipeline_library).
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT fgpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    {
        if (!turned_off("QILIN_NO_GPL") && has_extension(selected_extensions, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            has_extension(selected_extensions, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fgpl};
            vkGetPhysicalDeviceFeatures2(g.physical, &q);
            if (fgpl.graphicsPipelineLibrary) {
                VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT props{
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
                VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &props};
                vkGetPhysicalDeviceProperties2(g.physical, &p2);
                g.graphics_pipeline_library = true;
                g.gpl_fast_linking = props.graphicsPipelineLibraryFastLinking;
                dext.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
                dext.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
                fgpl.pNext = f13.pNext;
                f13.pNext = &fgpl;
            }
        }
    }
    // Optional: polygon offset in the console's 24-bit depth steps on a float depth attachment (see
    // Gpu::depth_bias_unorm).
    VkPhysicalDeviceDepthBiasControlFeaturesEXT fbias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    if (!turned_off("QILIN_NO_DEPTH_BIAS_CONTROL") && has_extension(selected_extensions, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
        VkPhysicalDeviceDepthBiasControlFeaturesEXT have_bias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have_bias};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (have_bias.depthBiasControl && have_bias.leastRepresentableValueForceUnormRepresentation) {
            g.depth_bias_unorm = true;
            g.depth_bias_exact = have_bias.depthBiasExact == VK_TRUE;
            fbias.depthBiasControl = VK_TRUE;
            fbias.leastRepresentableValueForceUnormRepresentation = VK_TRUE;
            fbias.depthBiasExact = have_bias.depthBiasExact;
            dext.push_back(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
            fbias.pNext = f13.pNext;
            f13.pNext = &fbias;
        }
    }
    // Optional: an attachment a pass leaves alone isn't loaded for it (see Gpu::load_none). No feature goes with it.
    for (const char* name : {VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME, VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME})
        if (!g.load_none && !turned_off("QILIN_NO_LOAD_NONE") && has_extension(selected_extensions, name)) g.load_none = true, dext.push_back(name);
    // Optional: targets read in place (see Gpu::local_read).
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR flocal{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
    if (!turned_off("QILIN_NO_LOCAL_READ") && has_extension(selected_extensions, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &flocal};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        if (flocal.dynamicRenderingLocalRead) {
            g.local_read = true;
            dext.push_back(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME);
            flocal.pNext = f13.pNext;
            f13.pNext = &flocal;
        }
    }
    // Optional: samplers with any border colour (see Gpu::custom_border_color). Without a format: the renderer's
    // samplers aren't made for one image.
    VkPhysicalDeviceCustomBorderColorFeaturesEXT fborder{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (!turned_off("QILIN_NO_CUSTOM_BORDER") && has_extension(selected_extensions, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
        VkPhysicalDeviceCustomBorderColorFeaturesEXT have_border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have_border};
        vkGetPhysicalDeviceFeatures2(g.physical, &q);
        VkPhysicalDeviceCustomBorderColorPropertiesEXT border_props{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &border_props};
        vkGetPhysicalDeviceProperties2(g.physical, &p2);
        if (have_border.customBorderColors && have_border.customBorderColorWithoutFormat &&
            border_props.maxCustomBorderColorSamplers > 0) {
            g.custom_border_color = true;
            g.max_custom_border_samplers = border_props.maxCustomBorderColorSamplers;
            fborder.customBorderColors = VK_TRUE;
            fborder.customBorderColorWithoutFormat = VK_TRUE;
            dext.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            fborder.pNext = f13.pNext;
            f13.pNext = &fborder;
        }
    }
    // Optional: the driver's reason for a lost device, for the log (device_fault.hpp).
    VkPhysicalDeviceFaultFeaturesEXT ffault;
    const bool tells_faults = has_extension(selected_extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME) && device_fault::offered(g.physical, ffault);
    if (tells_faults) {
        dext.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        ffault.pNext = f13.pNext;
        f13.pNext = &ffault;
    }
#if defined(__APPLE__)
    // (Its structure type's name is only there with every beta extension on, which changes volk's tables.)
    VkPhysicalDevicePortabilitySubsetFeaturesKHR fsubset{static_cast<VkStructureType>(1000163000)};
    if (has_extension(selected_extensions, "VK_KHR_portability_subset")) {
        dext.push_back("VK_KHR_portability_subset");
        // What Metal has of it, all asked for: a feature left out counts as missing.
        VkPhysicalDeviceFeatures2 subset{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fsubset};
        vkGetPhysicalDeviceFeatures2(g.physical, &subset);
        g.point_polygons = g.point_polygons && fsubset.pointPolygons == VK_TRUE;
        fsubset.pNext = f13.pNext;
        f13.pNext = &fsubset;
    }
#endif
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(dext.size());
    dci.ppEnabledExtensionNames = dext.data();
    if (const VkResult r = vkCreateDevice(g.physical, &dci, nullptr, &g.device); r != VK_SUCCESS) {
        g.device = VK_NULL_HANDLE;
        return r;
    }
    volkLoadDevice(g.device);
    if (tells_faults) device_fault::watch(g.device);
    vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    return VK_SUCCESS;
}
}  // namespace

void Gpu::destroy() {
    device_fault::forget(device);
    if (device) vkDestroyDevice(device, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
}

namespace {
uint32_t find_memory_type(const Gpu& gpu, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < gpu.memory.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (gpu.memory.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
}  // namespace

uint32_t Gpu::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const {
    const uint32_t type = find_memory_type(*this, bits, want);
    if (type == UINT32_MAX) die("Vulkan: no memory type with properties %#x", static_cast<unsigned>(want));
    return type;
}

bool Gpu::pipeline_cache_fits(const void* data, size_t size) const {
    // VkPipelineCacheHeaderVersionOne: its length and version, then the device and driver that made it.
    struct {
        uint32_t length, version, vendor, device;
        uint8_t uuid[VK_UUID_SIZE];
    } h;
    static_assert(sizeof h == 32);
    if (!data || size < sizeof h) return false;
    std::memcpy(&h, data, sizeof h);
    return h.length >= sizeof h && h.length <= size && h.version == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           h.vendor == properties.vendorID && h.device == properties.deviceID &&
           std::memcmp(h.uuid, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

namespace {
struct HostBufferResult {
    Buffer buffer;
    VkResult result = VK_SUCCESS;
    const char* operation = nullptr;
};

HostBufferResult make_host_buffer(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage, bool cached) {
    Buffer b;
    b.size = size;
    const auto failed = [&](VkResult result, const char* operation) -> HostBufferResult {
        b.destroy(gpu);
        return {{}, result, operation};
    };
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    const VkResult created = vkCreateBuffer(gpu.device, &bci, nullptr, &b.buffer);
    if (created != VK_SUCCESS) return {{}, created, "vkCreateBuffer"};
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(gpu.device, b.buffer, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    constexpr VkMemoryPropertyFlags kVisible = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = cached ? find_memory_type(gpu, req.memoryTypeBits, kVisible | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                           : UINT32_MAX;
    if (type == UINT32_MAX) type = find_memory_type(gpu, req.memoryTypeBits, kVisible);
    if (type == UINT32_MAX) return failed(VK_ERROR_FEATURE_NOT_PRESENT, "find host-visible, coherent Vulkan memory");
    mai.memoryTypeIndex = type;
    VkResult result = vkAllocateMemory(gpu.device, &mai, nullptr, &b.memory);
    if (result != VK_SUCCESS) {
        b.memory = VK_NULL_HANDLE;
        return failed(result, "vkAllocateMemory");
    }
    result = vkBindBufferMemory(gpu.device, b.buffer, b.memory, 0);
    if (result != VK_SUCCESS) return failed(result, "vkBindBufferMemory");
    result = vkMapMemory(gpu.device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped);
    if (result != VK_SUCCESS) return failed(result, "vkMapMemory");
    return {b};
}

Buffer host_buffer(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage, bool cached) {
    HostBufferResult result = make_host_buffer(gpu, size, usage, cached);
    if (result.result != VK_SUCCESS) check(result.result, result.operation);
    return result.buffer;
}
}  // namespace

Buffer Buffer::host_visible(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage) {
    return host_buffer(gpu, size, usage, false);
}

Buffer Buffer::host_readable(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage) {
    return host_buffer(gpu, size, usage, true);
}

Buffer Buffer::try_host_readable(const Gpu& gpu, VkDeviceSize size, VkBufferUsageFlags usage) {
    const auto result = make_host_buffer(gpu, size, usage, true);
    if (result.result == VK_ERROR_DEVICE_LOST) check(result.result, result.operation);
    return result.buffer;
}

void Buffer::destroy(const Gpu& gpu) {
    if (buffer) vkDestroyBuffer(gpu.device, buffer, nullptr);
    if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

bool is_depth(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 || f == VK_FORMAT_D16_UNORM ||
           f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

namespace {
struct ImageResult {
    Image image;
    VkResult result = VK_SUCCESS;
    const char* operation = nullptr;
};

ImageResult make_image(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels,
                       VkSampleCountFlagBits samples) {
    Image im;
    const auto failed = [&](VkResult result, const char* operation) -> ImageResult {
        im.destroy(gpu);
        return {{}, result, operation};
    };
    im.format = format;
    im.width = width;
    im.height = height;
    im.levels = levels;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = levels;
    ici.arrayLayers = 1;
    ici.samples = samples;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (const VkResult r = vkCreateImage(gpu.device, &ici, nullptr, &im.image); r != VK_SUCCESS) {
        im.image = VK_NULL_HANDLE;
        return failed(r, "vkCreateImage");
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(gpu.device, im.image, &req);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = gpu.memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (const VkResult r = vkAllocateMemory(gpu.device, &mai, nullptr, &im.memory); r != VK_SUCCESS) {
        im.memory = VK_NULL_HANDLE;
        return failed(r, "vkAllocateMemory");
    }
    if (const VkResult r = vkBindImageMemory(gpu.device, im.image, im.memory, 0); r != VK_SUCCESS) return failed(r, "vkBindImageMemory");
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = im.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {is_depth(format) ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, levels, 0, 1};
    if (const VkResult r = vkCreateImageView(gpu.device, &vci, nullptr, &im.view); r != VK_SUCCESS) {
        im.view = VK_NULL_HANDLE;
        return failed(r, "vkCreateImageView");
    }
    return {im};
}
}  // namespace

Image Image::create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels,
                    VkSampleCountFlagBits samples) {
    const ImageResult made = make_image(gpu, width, height, format, usage, levels, samples);
    if (made.result != VK_SUCCESS) check(made.result, made.operation);
    return made.image;
}

Image Image::try_create(const Gpu& gpu, uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage, uint32_t levels,
                        VkSampleCountFlagBits samples) {
    const ImageResult made = make_image(gpu, width, height, format, usage, levels, samples);
    if (made.result != VK_SUCCESS && made.result != VK_ERROR_OUT_OF_DEVICE_MEMORY && made.result != VK_ERROR_OUT_OF_HOST_MEMORY)
        check(made.result, made.operation);
    return made.image;
}

void Image::destroy(const Gpu& gpu) {
    if (view) vkDestroyImageView(gpu.device, view, nullptr);
    if (image) vkDestroyImage(gpu.device, image, nullptr);
    if (memory) vkFreeMemory(gpu.device, memory, nullptr);
    *this = {};
}

namespace {
// What an image in this layout is used for next: the stages a transition into it holds back. (Every stage, as it was,
// held the vertices of the frame after until this one's last pixel, a gap a tile-based GPU feels at each picture.)
VkMemoryBarrier2 use_after(VkImageLayout layout) {
    VkMemoryBarrier2 use{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    switch (layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            use.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            use.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:  // (no vertex shader reads the images this is for)
            use.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            use.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            use.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            use.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            use.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            use.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:  // the present waits for its semaphore, which this comes before
            use.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            break;
        default:
            use.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            use.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            break;
    }
    return use;
}
}  // namespace

void Transitions::add(VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    if (full()) die("Vulkan: more than %u images in one transition", kMost);
    const VkMemoryBarrier2 next = use_after(to);
    VkImageMemoryBarrier2& b = barriers_[count_++];
    b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    // What it waits for: the work its layout allows, where that says it. An image that is new, or that the caller drew,
    // for all before it.
    switch (from) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            b.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:  // (the stages use_after() let read it)
            b.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            break;
        default:
            b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            break;
    }
    b.dstStageMask = next.dstStageMask;
    b.dstAccessMask = next.dstAccessMask;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
}

void Transitions::record(VkCommandBuffer cmd) {
    if (!count_) return;
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = count_;
    d.pImageMemoryBarriers = barriers_;
    vkCmdPipelineBarrier2(cmd, &d);
    count_ = 0;
}

void transition(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkImageAspectFlags aspect) {
    Transitions one;
    one.add(image, from, to, aspect);
    one.record(cmd);
}

std::vector<uint8_t> read_image(const Gpu& gpu, const Image& image) {
    if (!image.image || !image.width || !image.height) return {};
    // Four bytes a pixel, which the buffer below is sized for: another format's copy ran past its end
    // (a 16-bit one: twice the buffer), and a depth image needs the depth aspect, not the colour's.
    switch (image.format) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: break;
        default: return {};
    }
    std::vector<uint8_t> pixels;
    if (uint64_t(image.width) * image.height > pixels.max_size() / 4) return {};
    try {
        pixels.resize(size_t(image.width) * image.height * 4);
    } catch (const std::bad_alloc&) {
        return {};
    }
    HostBufferResult staging = make_host_buffer(gpu, pixels.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
    if (staging.result != VK_SUCCESS) {
        if (staging.result == VK_ERROR_DEVICE_LOST) check(staging.result, staging.operation);
        return {};
    }
    struct Readback {
        const Gpu& gpu;
        Buffer buffer;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        ~Readback() {
            if (fence) vkDestroyFence(gpu.device, fence, nullptr);
            if (pool) vkDestroyCommandPool(gpu.device, pool, nullptr);
            buffer.destroy(gpu);
        }
    } readback{gpu, staging.buffer};
    const auto ok = [](VkResult result, const char* operation) {
        if (result == VK_ERROR_DEVICE_LOST) check(result, operation);
        return result == VK_SUCCESS;
    };

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    pci.queueFamilyIndex = gpu.family;
    VkCommandPool pool = VK_NULL_HANDLE;
    if (!ok(vkCreateCommandPool(gpu.device, &pci, nullptr, &pool), "vkCreateCommandPool")) return {};
    readback.pool = pool;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (!ok(vkAllocateCommandBuffers(gpu.device, &cai, &cmd), "vkAllocateCommandBuffers")) return {};
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!ok(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer")) return {};
    // (The same layout on both sides: only the wait for the work that drew it.)
    transition(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image.width, image.height, 1};
    vkCmdCopyImageToBuffer(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer.buffer, 1, &region);
    if (!ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer")) return {};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    if (!ok(vkCreateFence(gpu.device, &fci, nullptr, &fence), "vkCreateFence")) return {};
    readback.fence = fence;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    if (!ok(vkQueueSubmit2(gpu.queue, 1, &si, fence), "vkQueueSubmit2")) return {};
    wait_fence(gpu.device, fence, "a picture's copy");
    std::memcpy(pixels.data(), readback.buffer.mapped, pixels.size());
    return pixels;
}

}  // namespace qilin::host
