// The Vulkan check before a build (vulkan_check.hpp).
#include "vulkan_check.hpp"

#include "qilin/host/vulkan.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

namespace qilin::launcher {

#if !defined(__APPLE__)
namespace {

std::string version_text(uint32_t v) { return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)); }

std::string incompatible_device(const VolkInstanceTable& table, VkPhysicalDevice device,
                                const VkPhysicalDeviceProperties& properties) {
    if (properties.apiVersion < VK_API_VERSION_1_3) return "Vulkan " + version_text(properties.apiVersion);

    VkPhysicalDeviceVulkan13Features features{};
    features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceFeatures2 wrapper{};
    wrapper.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    wrapper.pNext = &features;
    table.vkGetPhysicalDeviceFeatures2(device, &wrapper);
    if (const char* missing = host::detail::missing_vulkan13_feature(features)) return std::string("missing ") + missing;

    uint32_t count = 0;
    table.vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> queues(count);
    if (count) table.vkGetPhysicalDeviceQueueFamilyProperties(device, &count, queues.data());
    queues.resize(std::min<size_t>(count, queues.size()));
    if (std::none_of(queues.begin(), queues.end(), [](const auto& queue) {
            return queue.queueCount && (queue.queueFlags & host::detail::kGraphicsCompute) == host::detail::kGraphicsCompute;
        })) return "no queue for graphics and compute";

    std::vector<VkExtensionProperties> extensions;
    const auto listed = host::detail::enumerate(extensions, [&](uint32_t* size, VkExtensionProperties* entries) {
        return table.vkEnumerateDeviceExtensionProperties(device, nullptr, size, entries);
    });
    if (listed != VK_SUCCESS) return "could not list device extensions";
    if (std::none_of(extensions.begin(), extensions.end(), [](const auto& extension) {
            return std::strcmp(extension.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        })) return "no swapchain support";
    return {};
}

#if defined(__linux__)
// The board's name from the device tree ("Raspberry Pi 4 Model B Rev 1.4").
bool raspberry_pi() {
    for (const char* file : {"/proc/device-tree/model", "/sys/firmware/devicetree/base/model"}) {
        std::ifstream f(file, std::ios::binary);
        const std::string model{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        if (model.find("Raspberry Pi") != std::string::npos) return true;
    }
    return false;
}
#endif

// What to do about it, for this computer.
std::string advice() {
#if defined(_WIN32)
    return "Update your graphics driver: any recent NVIDIA, AMD or Intel driver has Vulkan 1.3.";
#else
#if defined(__linux__)
    if (raspberry_pi()) return "Update Raspberry Pi OS: Trixie or later has Vulkan 1.3 for the Raspberry Pi 4 and 5.";
#endif
    return "Install your graphics driver's Vulkan support (Mesa's mesa-vulkan-drivers, or your NVIDIA driver's), then start this again.";
#endif
}

}  // namespace
#endif

std::expected<void, std::string> check_vulkan() {
#if defined(__APPLE__)
    return {};  // the Mac download carries MoltenVK in the app, where the game (not this check) finds it
#else
    const std::string needs = "The game needs a graphics driver with Vulkan 1.3. ";
    // Once it has worked: volkInitialize loads the Vulkan loader again at each call (each build), and
    // never lets it go. (Asked again until then: a driver installed while the launcher is open.)
    static std::mutex loader_mutex;
    static bool loaded = false;
    const std::lock_guard lock(loader_mutex);
    if (!loaded) loaded = volkInitialize() == VK_SUCCESS;
    if (!loaded) return std::unexpected(needs + "This computer has no Vulkan driver at all. " + advice());
    const uint32_t loader = volkGetInstanceVersion();
    if (loader < VK_API_VERSION_1_3)
        return std::unexpected(needs + "This computer's Vulkan is version " + version_text(loader) + ". " + advice());

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "QilinRecomp launcher";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS)
        return std::unexpected(needs + "Vulkan doesn't start on this computer. " + advice());
    VolkInstanceTable table{};
    volkLoadInstanceTable(&table, instance);
    const auto destroy = [&](VkInstance handle) { table.vkDestroyInstance(handle, nullptr); };
    const std::unique_ptr<VkInstance_T, decltype(destroy)> owned(instance, destroy);
    std::vector<VkPhysicalDevice> devices;
    const auto listed = host::detail::enumerate(devices, [&](uint32_t* count, VkPhysicalDevice* entries) {
        return table.vkEnumeratePhysicalDevices(instance, count, entries);
    });
    if (listed != VK_SUCCESS)
        return std::unexpected(needs + "Vulkan couldn't list graphics devices. " + advice());

    bool hardware = false, good_software = false;
    std::string rejected;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties p{};
        table.vkGetPhysicalDeviceProperties(d, &p);
        const std::string reason = incompatible_device(table, d, p);
        if (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            hardware = true;
            if (reason.empty()) return {};
        } else if (reason.empty()) {
            good_software = true;
            continue;
        }
        rejected += "\n" + std::string(p.deviceName) + " (" + reason + ")";
    }
    if (!hardware && good_software) return {};
    if (!rejected.empty())
        return std::unexpected(needs + "No device meets the game's requirements." + rejected + "\n" + advice());
    return std::unexpected(needs + "Vulkan finds no graphics device on this computer. " + advice());
#endif
}

}  // namespace qilin::launcher
