// heat.hpp's power_saving. (Not beside thermal_status: that library is made without SDL.)
#include "qilin/host/heat.hpp"

#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include <jni.h>
#elif defined(QILIN_IOS)
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace qilin::host {

bool power_saving() {
#if defined(__ANDROID__)
    // GameActivity.java's savesPower().
    auto* const env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto* const activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return false;
    bool saving = false;
    jclass type = env->GetObjectClass(activity);
    if (const jmethodID asked = env->GetMethodID(type, "savesPower", "()Z")) saving = env->CallBooleanMethod(activity, asked) == JNI_TRUE;
    if (env->ExceptionCheck()) env->ExceptionClear(), saving = false;
    env->DeleteLocalRef(type);
    env->DeleteLocalRef(activity);
    return saving;
#elif defined(QILIN_IOS)
    const auto type = objc_getClass("NSProcessInfo");
    const id info = type ? reinterpret_cast<id (*)(Class, SEL)>(objc_msgSend)(type, sel_registerName("processInfo")) : id{};
    return info && reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("isLowPowerModeEnabled"));
#else
    return false;
#endif
}

}  // namespace qilin::host
