// The computer having slept (computer_sleep.hpp).
#include "qilin/host/computer_sleep.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

namespace qilin::host {

int64_t slept_ms() {
#if defined(_WIN32)
    ULONGLONG awake = 0;  // in 100 ns
    if (!QueryUnbiasedInterruptTime(&awake)) return 0;
    return static_cast<int64_t>(GetTickCount64()) - static_cast<int64_t>(awake / 10000);
#elif defined(__APPLE__)
    mach_timebase_info_data_t base{};
    if (mach_timebase_info(&base) != KERN_SUCCESS || base.denom == 0) return 0;
    const uint64_t awake = mach_absolute_time(), all = mach_continuous_time();
    return all < awake ? 0 : static_cast<int64_t>(static_cast<double>(all - awake) * base.numer / base.denom / 1e6);
#elif defined(CLOCK_BOOTTIME)
    timespec all{}, awake{};
    if (clock_gettime(CLOCK_MONOTONIC, &awake) != 0 || clock_gettime(CLOCK_BOOTTIME, &all) != 0) return 0;
    return static_cast<int64_t>(all.tv_sec - awake.tv_sec) * 1000 + static_cast<int64_t>(all.tv_nsec - awake.tv_nsec) / 1'000'000;
#else
    return 0;
#endif
}

}  // namespace qilin::host
