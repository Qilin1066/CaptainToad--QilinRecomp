#pragma once
// How much memory the system could still give out without pushing anything out: free, or holding files it can read again.
#include <cstdint>
#include <optional>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <cinttypes>
#include <cstdio>
#include <memory>
#endif

namespace nx {

inline std::optional<uint64_t> free_memory() {
#if defined(_WIN32)
    MEMORYSTATUSEX now{};
    now.dwLength = sizeof now;
    return GlobalMemoryStatusEx(&now) ? std::optional<uint64_t>(now.ullAvailPhys) : std::nullopt;
#elif defined(__APPLE__)
    vm_statistics64_data_t now{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page = 0;
    const mach_port_t host = mach_host_self();
    const bool ok = host_page_size(host, &page) == KERN_SUCCESS &&
                    host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&now), &count) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), host);
    if (!ok) return std::nullopt;
    return (uint64_t(now.free_count) + now.inactive_count + now.purgeable_count) * page;
#else
    const std::unique_ptr<FILE, int (*)(FILE*)> f(std::fopen("/proc/meminfo", "re"), std::fclose);
    char line[128];
    uint64_t kilobytes = 0;
    while (f && std::fgets(line, sizeof line, f.get()))
        if (std::sscanf(line, "MemAvailable: %" SCNu64, &kilobytes) == 1) return kilobytes << 10;
    return std::nullopt;
#endif
}

}  // namespace nx
