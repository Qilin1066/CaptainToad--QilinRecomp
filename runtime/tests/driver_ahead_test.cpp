// The driver loaded beside the window (driver_ahead.hpp) with made-up Vulkan loaders: none, one without a driver, one that
// refuses, a slow one, one that hangs, and one that crashes (in a process of its own: `crash`).
#include "driver_ahead.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <string>

using namespace std::chrono_literals;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) ++failures, std::printf("FAIL %s\n", what);
}

std::atomic<int> g_made{0}, g_gone{0};
std::atomic<uint32_t> g_asked_version{0};
std::atomic<int> g_create_ms{0};
std::atomic<VkResult> g_answer{VK_SUCCESS};
std::atomic<bool> g_no_destroy{false};
int g_instance = 0;

VKAPI_ATTR VkResult VKAPI_CALL create(const VkInstanceCreateInfo* info, const VkAllocationCallbacks*, VkInstance* out) {
    g_asked_version = info->pApplicationInfo ? info->pApplicationInfo->apiVersion : 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(g_create_ms.load()));
    if (g_answer != VK_SUCCESS) return g_answer;
    ++g_made;
    *out = reinterpret_cast<VkInstance>(&g_instance);
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL destroy(VkInstance instance, const VkAllocationCallbacks*) {
    if (instance == reinterpret_cast<VkInstance>(&g_instance)) ++g_gone;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get(VkInstance instance, const char* name) {
    if (!instance && !std::strcmp(name, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(&create);
    if (instance && !std::strcmp(name, "vkDestroyInstance") && !g_no_destroy) return reinterpret_cast<PFN_vkVoidFunction>(&destroy);
    return nullptr;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_nothing(VkInstance, const char*) { return nullptr; }

PFN_vkGetInstanceProcAddr whole() { return &get; }

std::chrono::milliseconds took(const std::function<void()>& what) {
    const auto start = std::chrono::steady_clock::now();
    what();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
}
bool comes(const std::function<bool()>& what) {
    for (int k = 0; k < 500 && !what(); ++k) std::this_thread::sleep_for(10ms);
    return what();
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && !std::strcmp(argv[1], "crash")) {
#if defined(_WIN32)
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);  // (no window about it)
#endif
        // A driver that crashes takes the program with it, as in the renderer: never a run that goes on without a word.
        nx::DriverAhead driver([]() -> PFN_vkGetInstanceProcAddr {
            volatile int* volatile nowhere = nullptr;
            *nowhere = 1;
            return nullptr;
        });
        std::this_thread::sleep_for(5s);
        return 0;
    }

    { const nx::DriverAhead driver(&whole); }
    check(g_made == 1 && g_gone == 1, "an instance made and put away");
    check(g_asked_version == VK_API_VERSION_1_3, "asked for Vulkan 1.3");

    { const nx::DriverAhead driver([]() -> PFN_vkGetInstanceProcAddr { return nullptr; }); }
    { const nx::DriverAhead driver([]() -> PFN_vkGetInstanceProcAddr { return &get_nothing; }); }
    g_answer = VK_ERROR_INCOMPATIBLE_DRIVER;
    { const nx::DriverAhead driver(&whole); }
    g_answer = VK_SUCCESS;
    check(g_made == 1 && g_gone == 1, "no loader, an empty one, no driver: nothing made and nothing put away");
    g_no_destroy = true;
    { const nx::DriverAhead driver(&whole); }
    g_no_destroy = false;
    check(g_made == 2 && g_gone == 1, "a loader without vkDestroyInstance: its instance is left");

    // The window ends first (it couldn't be made): the load under way is waited for, and its instance goes.
    g_create_ms = 150;
    const auto waited = took([] { const nx::DriverAhead driver(&whole); });
    check(waited >= 100ms && g_made == 3 && g_gone == 2, "the end waits for a load under way");
    g_create_ms = 0;

    // A driver that hangs: the end comes all the same, and what it makes long after is put away.
    {
        const auto open = std::make_shared<std::promise<void>>();
        const std::shared_future<void> gate = open->get_future().share();
        const auto hung = took([&] {
            const nx::DriverAhead driver([gate]() -> PFN_vkGetInstanceProcAddr { return gate.wait(), &get; }, 100ms);
        });
        check(hung >= 90ms && hung < 3s, "a hanging driver is left after a while");
        check(g_made == 3, "nothing of it yet");
        open->set_value();
        check(comes([] { return g_gone == 3; }) && g_made == 4, "what it makes afterwards is put away");
    }
    // Closed at every moment of the load.
    for (int k = 0; k < 200; ++k) {
        const nx::DriverAhead driver(&whole, std::chrono::milliseconds(k % 2));
        for (int spin = 0; spin < k; ++spin) std::this_thread::yield();
    }
    check(comes([] { return g_gone == 203; }) && g_made == 204, "200 closed at any moment: each instance put away once");

    std::string crash = "\"" + std::string(argv[0]) + "\" crash";
#if defined(_WIN32)
    crash = "\"" + crash + "\"";  // (cmd takes the outer ones off)
#endif
    check(std::system(crash.c_str()) != 0, "a driver that crashes ends the program");

    if (failures) return 1;
    std::printf("toad_driver_ahead_test: ok\n");
    return 0;
}
