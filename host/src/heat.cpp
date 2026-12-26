#include "qilin/host/heat.hpp"

#if defined(__ANDROID__)
#include <android/thermal.h>
#elif defined(QILIN_IOS)
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace qilin::host {

int thermal_status() {
#if defined(__ANDROID__)
    static AThermalManager* const manager = AThermal_acquireManager();  // (kept: for as long as the program runs)
    const int status = manager ? static_cast<int>(AThermal_getCurrentThermalStatus(manager)) : 0;
    return status > 0 ? status : 0;
#elif defined(QILIN_IOS)
    // [NSProcessInfo.processInfo thermalState]: 0 nominal, 1 fair, 2 serious, 3 critical.
    static const id info = [] {
        const auto type = objc_getClass("NSProcessInfo");
        return type ? reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(type, sel_registerName("processInfo")) : id{};
    }();
    if (!info) return 0;
    const long state = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState"));
    return state <= 1 ? static_cast<int>(state > 0 ? state : 0) : static_cast<int>(state) + 1;  // serious: Android's severe
#else
    return 0;
#endif
}

}  // namespace qilin::host
