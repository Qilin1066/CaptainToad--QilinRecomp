#pragma once

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>

namespace nx {

enum class Fsr3Mode : uint8_t { off, native, quality, balanced, performance };
inline constexpr std::string_view kFsr3Modes[] = {"off", "native", "quality", "balanced", "performance"};

// Any case and spaces around it (as players type it: TOAD_FSR3=Quality).
inline bool parse_fsr3_mode(std::string_view name, Fsr3Mode& mode) {
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.remove_prefix(1);
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.remove_suffix(1);
    std::string lower(name);
    for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
    for (unsigned i = 0; i < std::size(kFsr3Modes); ++i) {
        if (lower == kFsr3Modes[i]) {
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
        else if (*value && !parse_fsr3_mode(value, mode))  // (said: a typo quietly kept the settings' mode)
            std::fprintf(stderr, "TOAD_FSR3=%s isn't one of off, native, quality, balanced, performance (or 0, 1): "
                                 "the settings' FSR 3 mode is kept\n", value);
    }
    if (const char* value = std::getenv("TOAD_FSR3_FRAME_GENERATION"); value && *value) {
        const std::string_view v(value);
        if (v == "1" || v == "0") generation = v == "1";
        else std::fprintf(stderr, "TOAD_FSR3_FRAME_GENERATION=%s isn't 0 or 1: the settings' frame generation is kept\n", value);
    }
    const char* trace = std::getenv("TOAD_FSR3_TRACE");
    constexpr float ratios[] = {0.0f, 1.0f, 1.5f, 1.7f, 2.0f};
    const auto index = unsigned(mode);
    const float ratio = supported && index < std::size(ratios) ? ratios[index] : 0.0f;
    return fsr3_startup_config = {ratio, ratio > 0 && generation, trace && std::string_view(trace) == "1"};
}

inline Fsr3Config fsr3_config() { return fsr3_startup_config; }

}  // namespace nx
