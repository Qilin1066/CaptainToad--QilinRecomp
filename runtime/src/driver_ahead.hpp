#pragma once
// The graphics driver loaded on a thread of its own while the window is made. The Vulkan loader's first call reads every
// driver and layer of the computer from the disk, a quarter to three quarters of a second for one of them, and did it with
// the window made already and nothing in it. Asked by two threads, the loader lets the second wait for the first; and
// while the instance made here is there, the driver stays loaded for the renderer's own.
//
// Windows and Linux: elsewhere the driver is part of the program or of the system. Without a loader or a driver nothing
// happens here, and the renderer says what is missing.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>

#include <vulkan/vulkan_core.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <dlfcn.h>
#endif

namespace nx {

class DriverAhead {
public:
    using Loader = std::function<PFN_vkGetInstanceProcAddr()>;  // null: there is none

    // The system's loader (never let go: the renderer has it too).
    static PFN_vkGetInstanceProcAddr system_loader() {
#if defined(_WIN32)
        const HMODULE loader = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void*>(GetProcAddress(loader, "vkGetInstanceProcAddr"))) : nullptr;
#elif defined(__linux__) && !defined(__ANDROID__)
        void* const loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return loader ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr")) : nullptr;
#else
        return nullptr;
#endif
    }

    DriverAhead() {
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
        begin(&system_loader);
#endif
    }
    explicit DriverAhead(Loader loader, std::chrono::milliseconds patience = kPatience) : patience_(patience) { begin(std::move(loader)); }

    // The renderer has a device, or there won't be one: what was made here goes. A driver that hangs in loading isn't waited
    // for longer than `patience`: the thread is left to itself then, and puts away what it still makes.
    ~DriverAhead() {
        if (!thread_.joinable()) return;
        {
            std::unique_lock hold(work_->lock);
            if (!work_->ended.wait_for(hold, patience_, [this] { return work_->done; })) {
                work_->left = true;
                hold.unlock();
                thread_.detach();
                return;
            }
        }
        thread_.join();
        if (work_->instance) work_->destroy(work_->instance, nullptr);
    }
    DriverAhead(const DriverAhead&) = delete;
    DriverAhead& operator=(const DriverAhead&) = delete;

private:
    static constexpr std::chrono::milliseconds kPatience{3000};

    struct Work {
        std::mutex lock;
        std::condition_variable ended;
        bool done = false, left = false;
        PFN_vkDestroyInstance destroy = nullptr;
        VkInstance instance = VK_NULL_HANDLE;

        void load(const Loader& loader) {
            const PFN_vkGetInstanceProcAddr get = loader();
            const auto create = get ? reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance")) : nullptr;
            if (!create) return;
            VkApplicationInfo app{};
            app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, app.apiVersion = VK_API_VERSION_1_3;
            VkInstanceCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, info.pApplicationInfo = &app;
            VkInstance made = VK_NULL_HANDLE;
            if (create(&info, nullptr, &made) != VK_SUCCESS) return;
            destroy = reinterpret_cast<PFN_vkDestroyInstance>(get(made, "vkDestroyInstance"));
            if (destroy) instance = made;
        }
    };

    void begin(Loader loader) {
        try {
            work_ = std::make_shared<Work>();
            thread_ = std::thread([work = work_, load_with = std::move(loader)] {
                work->load(load_with);
                std::unique_lock hold(work->lock);
                work->done = true;
                if (work->left) {  // (nobody waits any more)
                    hold.unlock();
                    if (work->instance) work->destroy(work->instance, nullptr);
                    return;
                }
                work->ended.notify_all();
            });
        } catch (const std::system_error&) {  // (no thread to be had: the renderer loads it)
        } catch (const std::bad_alloc&) {
        }
    }

    std::chrono::milliseconds patience_ = kPatience;
    std::shared_ptr<Work> work_;
    std::thread thread_;
};

}  // namespace nx
