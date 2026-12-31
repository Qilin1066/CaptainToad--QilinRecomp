// Why the driver lost the graphics device, in its own words, where it says (VK_EXT_device_fault: an address the
// GPU couldn't read, a hang). A report of a lost device otherwise ends at the call that found it out.
//
// Runtime code: no std::format (macOS 10.15).
#pragma once

#include <volk.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace qilin::host::device_fault {

struct Watched {
    std::mutex lock;
    VkDevice device = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;  // never submitted: its status says whether the device is lost
};
inline Watched& watched() {
    static Watched w;
    return w;
}
// Whether the device offers it: `features` then is what to enable (with VK_EXT_DEVICE_FAULT_EXTENSION_NAME).
inline bool offered(VkPhysicalDevice physical, VkPhysicalDeviceFaultFeaturesEXT& features) {
    features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &features};
    vkGetPhysicalDeviceFeatures2(physical, &q);
    features.pNext = nullptr;
    features.deviceFaultVendorBinary = VK_FALSE;  // (not read)
    return features.deviceFault == VK_TRUE;
}
// A device made with it enabled, and before that device is destroyed.
inline void watch(VkDevice device) {
    Watched& w = watched();
    const std::lock_guard l(w.lock);
    const VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkGetDeviceFaultInfoEXT && vkCreateFence(device, &info, nullptr, &w.fence) == VK_SUCCESS) w.device = device;
}
inline void forget(VkDevice device) {
    Watched& w = watched();
    const std::lock_guard l(w.lock);
    if (!device || w.device != device) return;
    vkDestroyFence(device, w.fence, nullptr);
    w.device = VK_NULL_HANDLE, w.fence = VK_NULL_HANDLE;
}
// What the driver says of the watched device's loss; empty where it says nothing or the device isn't lost (only a
// lost one may be asked).
inline std::string report() {
    Watched& w = watched();
    const std::lock_guard l(w.lock);
    if (!w.device || !vkGetDeviceFaultInfoEXT || vkGetFenceStatus(w.device, w.fence) != VK_ERROR_DEVICE_LOST) return {};
    VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (vkGetDeviceFaultInfoEXT(w.device, &counts, nullptr) != VK_SUCCESS) return {};
    counts.addressInfoCount = std::min(counts.addressInfoCount, 4u), counts.vendorInfoCount = std::min(counts.vendorInfoCount, 4u);
    counts.vendorBinarySize = 0;
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
    VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
    info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
    info.pVendorInfos = vendor.empty() ? nullptr : vendor.data();
    const VkResult got = vkGetDeviceFaultInfoEXT(w.device, &counts, &info);
    if (got != VK_SUCCESS && got != VK_INCOMPLETE) return {};
    std::string text = std::string("the driver's fault report: ") + (info.description[0] ? info.description : "(nothing)");
    for (uint32_t i = 0; i < counts.addressInfoCount; ++i) {
        char at[64];
        std::snprintf(at, sizeof at, "; address %#llx, kind %d", static_cast<unsigned long long>(addresses[i].reportedAddress),
                      static_cast<int>(addresses[i].addressType));
        text += at;
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; ++i)
        text += std::string("; ") + vendor[i].description + " (" + std::to_string(vendor[i].vendorFaultCode) + ")";
    return text;
}

}  // namespace qilin::host::device_fault
