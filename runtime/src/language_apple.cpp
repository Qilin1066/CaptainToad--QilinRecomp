// The system's preferred language on macOS and iOS (language.hpp), apart from svc_settings.cpp: CoreFoundation's
// headers bring Mac types (Handle, Ptr, ...) into the global namespace.
#include "language.hpp"

#include <CoreFoundation/CoreFoundation.h>

namespace nx::lang {

std::string apple_preferred_language() {
    std::string out;
    const CFArrayRef languages = CFLocaleCopyPreferredLanguages();  // "fr-FR", "zh-Hans-CN", "en-GB", ...
    if (!languages) return out;
    if (CFArrayGetCount(languages) > 0) {
        const auto first = static_cast<CFStringRef>(CFArrayGetValueAtIndex(languages, 0));
        char name[64];
        if (first && CFStringGetCString(first, name, sizeof name, kCFStringEncodingUTF8)) out = name;
    }
    CFRelease(languages);
    return out;
}

}  // namespace nx::lang
