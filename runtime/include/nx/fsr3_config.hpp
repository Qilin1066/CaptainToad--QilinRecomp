#pragma once

#include <cstdlib>
#include <cstdint>
#include <string_view>

namespace nx {

enum class Fsr3Mode : uint8_t { off, native, quality, balanced, performance };
inline constexpr std::string_view kFsr3Modes[] = {"off", "native", "quality", "balanced", "performance"};

inline bool parse_fsr3_mode(std::string_view name, Fsr3Mode& mode) {
    for (unsigned i = 0; i < 5; ++i) {
        if (name == kFsr3Modes[i]) {
            mode = Fsr3Mode(i);
            return true;
        }
    }
    return false;
}

struct Fsr3Config {
    float ratio = 0;
    bool generation = false, trace = false;

    bool enabled() const { return ratio > 0; }
};

// Configured by the host before it launches the guest or attaches the renderer.
inline Fsr3Config fsr3_startup_config;

inline Fsr3Config configure_fsr3(Fsr3Mode mode, bool generation, bool supported) {
    if (const char* value = std::getenv("TOAD_FSR3")) {
        if (std::string_view(value) == "1") mode = Fsr3Mode::native;
        else if (std::string_view(value) == "0") mode = Fsr3Mode::off;
        else parse_fsr3_mode(value, mode);
    }
    if (const char* value = std::getenv("TOAD_FSR3_FRAME_GENERATION")) generation = std::string_view(value) == "1";
    const char* trace = std::getenv("TOAD_FSR3_TRACE");
    constexpr float ratios[] = {0.0f, 1.0f, 1.5f, 1.7f, 2.0f};
    const float ratio = supported ? ratios[unsigned(mode)] : 0.0f;
    return fsr3_startup_config = {ratio, ratio > 0 && generation, trace && std::string_view(trace) == "1"};
}

inline Fsr3Config fsr3_config() { return fsr3_startup_config; }

}  // namespace nx
