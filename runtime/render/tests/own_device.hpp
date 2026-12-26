#pragma once
// A Vulkan 1.3 device of the test's own (no window, no display), with VK_EXT_graphics_pipeline_library and the
// extended dynamic states where asked for and the device has them: for the pipeline store on its own, with exactly
// the features a test wants. Loads volk's device functions for it: create the host's Display only after destroy().
#include <cstdio>
#include <cstring>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace toad_test {

// A Vulkan structure with its type (and next), the rest zero.
template <class T>
T make(VkStructureType type, void* next = nullptr) {
    T v{};
    v.sType = type;
    v.pNext = next;
    return v;
}

struct OwnDevice {
    qilin::host::Gpu gpu;
    bool library = false;  // VK_EXT_graphics_pipeline_library with fast linking, enabled
    bool dynamic = false;  // VK_EXT_extended_dynamic_state3's blend states and VK_EXT_vertex_input_dynamic_state

    bool create(bool want_library, bool want_dynamic = false) {
        if (volkInitialize() != VK_SUCCESS || volkGetInstanceVersion() < VK_API_VERSION_1_3) return false;
        auto app = toad_test::make<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_3;
        auto ici = toad_test::make<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        ici.pApplicationInfo = &app;
        if (vkCreateInstance(&ici, nullptr, &gpu.instance) != VK_SUCCESS) return false;
        volkLoadInstance(gpu.instance);
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(gpu.instance, &n, nullptr);
        std::vector<VkPhysicalDevice> devs(n);
        vkEnumeratePhysicalDevices(gpu.instance, &n, devs.data());
        for (VkPhysicalDevice d : devs) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(d, &p);
            if (p.apiVersion < VK_API_VERSION_1_3) continue;
            if (!gpu.physical || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) gpu.physical = d, gpu.properties = p;
        }
        if (!gpu.physical) return false;
        gpu.name = gpu.properties.deviceName;
        vkGetPhysicalDeviceMemoryProperties(gpu.physical, &gpu.memory);
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &qn, qs.data());
        for (uint32_t k = 0; k < qn; ++k)
            if (qs[k].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                gpu.family = k;
                break;
            }

        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        vkEnumerateDeviceExtensionProperties(gpu.physical, nullptr, &en, exts.data());
        auto has = [&](const char* name) {
            for (const auto& e : exts)
                if (std::strcmp(e.extensionName, name) == 0) return true;
            return false;
        };
        auto gplf = toad_test::make<VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT);
        auto gplp = toad_test::make<VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT);
        if (want_library && has(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            has(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
            auto f = toad_test::make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &gplf);
            vkGetPhysicalDeviceFeatures2(gpu.physical, &f);
            auto p = toad_test::make<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &gplp);
            vkGetPhysicalDeviceProperties2(gpu.physical, &p);
            library = gplf.graphicsPipelineLibrary && gplp.graphicsPipelineLibraryFastLinking;
        }
        auto eds3 = toad_test::make<VkPhysicalDeviceExtendedDynamicState3FeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT);
        auto vids = toad_test::make<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT);
        if (want_dynamic && has(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) &&
            has(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) {
            eds3.pNext = &vids;
            auto f = toad_test::make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &eds3);
            vkGetPhysicalDeviceFeatures2(gpu.physical, &f);
            dynamic = eds3.extendedDynamicState3ColorBlendEnable && eds3.extendedDynamicState3ColorBlendEquation &&
                      eds3.extendedDynamicState3ColorWriteMask && eds3.extendedDynamicState3AlphaToCoverageEnable &&
                      vids.vertexInputDynamicState;
            if (dynamic) {
                auto on3 = toad_test::make<VkPhysicalDeviceExtendedDynamicState3FeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, &vids);
                on3.extendedDynamicState3ColorBlendEnable = on3.extendedDynamicState3ColorBlendEquation =
                    on3.extendedDynamicState3ColorWriteMask = on3.extendedDynamicState3AlphaToCoverageEnable = VK_TRUE;
                eds3 = on3;
                vids.pNext = nullptr;
                gpu.dynamic_blend = gpu.dynamic_alpha_to_coverage = gpu.dynamic_vertex_input = true;
            }
        }
        const float priority = 1;
        auto qci = toad_test::make<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        qci.queueFamilyIndex = gpu.family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        auto f13 = toad_test::make<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        f13.dynamicRendering = VK_TRUE;
        f13.synchronization2 = VK_TRUE;
        auto f2 = toad_test::make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13);
        VkPhysicalDeviceFeatures have{};
        vkGetPhysicalDeviceFeatures(gpu.physical, &have);
        f2.features.independentBlend = have.independentBlend;
        f2.features.geometryShader = have.geometryShader;
        f2.features.fillModeNonSolid = have.fillModeNonSolid;
        f2.features.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
        f2.features.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
        f2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
        f2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
        gpu.independent_blend = have.independentBlend;
        gpu.geometry_shader = have.geometryShader;
        gpu.fill_mode_non_solid = have.fillModeNonSolid;
#if !defined(__APPLE__)  // (Metal has no point mode)
        gpu.point_polygons = have.fillModeNonSolid;
#endif
        gpu.vertex_stores = have.vertexPipelineStoresAndAtomics;
        gpu.fragment_stores = have.fragmentStoresAndAtomics;
        std::vector<const char*> dext;
        if (library) {
            dext = {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME};
            gplf.pNext = f13.pNext;
            f13.pNext = &gplf;
        }
        if (dynamic) {
            dext.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            dext.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
            vids.pNext = f13.pNext;
            f13.pNext = &eds3;
        }
        auto dci = toad_test::make<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2);
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = uint32_t(dext.size());
        dci.ppEnabledExtensionNames = dext.data();
        if (vkCreateDevice(gpu.physical, &dci, nullptr, &gpu.device) != VK_SUCCESS) return false;
        volkLoadDevice(gpu.device);
        vkGetDeviceQueue(gpu.device, gpu.family, 0, &gpu.queue);
        return true;
    }

    void destroy() {
        if (gpu.device) vkDeviceWaitIdle(gpu.device), vkDestroyDevice(gpu.device, nullptr);
        if (gpu.instance) vkDestroyInstance(gpu.instance, nullptr);
        gpu.device = VK_NULL_HANDLE, gpu.instance = VK_NULL_HANDLE;
    }
};

// A copy of a SPIR-V module that differs only by a debug string (OpString) holding `nonce`: a driver's own shader
// cache has never seen it, so its first compile is a cold one.
inline std::vector<uint32_t> with_nonce(const uint32_t* words, size_t count, uint32_t nonce) {
    std::vector<uint32_t> out(words, words + 5);
    const uint32_t id = out[3]++;  // the id bound: one more id
    size_t at = 5;
    while (at < count) {  // past capabilities, extensions, imports, memory model, entry points, execution modes
        const uint32_t op = words[at] & 0xffff, n = words[at] >> 16;
        if (op != 17 && op != 10 && op != 11 && op != 14 && op != 15 && op != 16 && op != 331) break;
        at += n ? n : 1;
    }
    out.insert(out.end(), words + 5, words + at);
    char text[12]{};
    std::snprintf(text, sizeof text, "n%08x", nonce);  // 9 characters and the terminator: 3 words
    uint32_t s[3]{};
    std::memcpy(s, text, 10);
    out.insert(out.end(), {(5u << 16) | 7u, id, s[0], s[1], s[2]});  // OpString
    out.insert(out.end(), words + at, words + count);
    return out;
}

}  // namespace toad_test
