#include "qilin/host/screen_dark.hpp"

#include <atomic>
#include <cstring>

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

namespace {
std::atomic<bool> g_dark{false};

#if defined(_WIN32)
// Told by the system on a thread of its own, once at first with how it is now.
ULONG CALLBACK on_power(void*, ULONG type, void* setting) {
    const auto* const now = static_cast<const POWERBROADCAST_SETTING*>(setting);
    if (type != PBT_POWERSETTINGCHANGE || !now || now->DataLength < sizeof(DWORD)) return 0;
    DWORD state = 1;  // 0 off, 1 on, 2 dimmed
    std::memcpy(&state, now->Data, sizeof state);
    static std::atomic<bool> lit{false};
    if (lit.exchange(state != 0) && state == 0) g_dark.store(true);
    return 0;
}
#endif
}  // namespace

void watch_screen_dark() {
#if defined(_WIN32)
    // GUID_SESSION_DISPLAY_STATUS, and what powrprof.h has (not linked: the library is on every Windows).
    static constexpr GUID kDisplay{0x2B84C20E, 0xAD23, 0x4DDF, {0x93, 0xDB, 0x05, 0xFF, 0xBD, 0x7E, 0xFC, 0xA5}};
    struct Subscribe {
        ULONG(CALLBACK* callback)(void*, ULONG, void*);
        void* context;
    };
    static Subscribe subscribe{on_power, nullptr};
    static std::atomic<bool> asked{false};
    if (asked.exchange(true)) return;
    const HMODULE lib = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return;
    using Register = DWORD(WINAPI*)(const GUID*, DWORD, HANDLE, void**);
    const auto ask = reinterpret_cast<Register>(reinterpret_cast<void*>(GetProcAddress(lib, "PowerSettingRegisterNotification")));
    void* registered = nullptr;  // (for as long as the program runs)
    constexpr DWORD kCallback = 2;  // DEVICE_NOTIFY_CALLBACK
    if (ask) (void)ask(&kDisplay, kCallback, &subscribe, &registered);
#endif
}

bool take_screen_dark() { return g_dark.exchange(false); }

}  // namespace qilin::host
