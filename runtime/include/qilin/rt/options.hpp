// Checked numeric values for runtime options and diagnostic arguments.
#pragma once

#include <cerrno>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace qilin::rt {
inline std::string_view trim_number(std::string_view text) {
    constexpr std::string_view whitespace = " \t\n\r\f\v";
    const auto first = text.find_first_not_of(whitespace);
    if (first == text.npos) return {};
    return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

template <std::integral T>
std::optional<T> parse_integer(std::string_view text, int base = 10) {
    text = trim_number(text);
    if (text.starts_with('+')) {
        text.remove_prefix(1);
        if (text.starts_with('-')) return std::nullopt;
    }
    if (text.empty()) return std::nullopt;
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

inline std::optional<double> parse_finite_real(std::string_view text) {
    const std::string number(trim_number(text));
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(number.c_str(), &end);
    if (errno == ERANGE || end == number.c_str() || end != number.c_str() + number.size() || !std::isfinite(value))
        return std::nullopt;
    return value;
}

template <std::integral T>
std::optional<T> env_integer(const char* name) {
    if (const char* text = std::getenv(name)) return parse_integer<T>(text);
    return std::nullopt;
}

inline std::optional<double> env_finite_real(const char* name) {
    if (const char* text = std::getenv(name)) return parse_finite_real(text);
    return std::nullopt;
}

// An on/off value, any case, spaces around it ignored: 1, on, true, yes / 0, off, false, no. Anything else (and
// empty) is no answer, so that TOAD_X=false or TOAD_X=off doesn't turn X on as "set and not 0" did.
inline std::optional<bool> parse_switch(std::string_view text) {
    text = trim_number(text);
    if (text.empty() || text.size() > 5) return std::nullopt;
    char lower[6] = {};
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        lower[i] = c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
    }
    const std::string_view v(lower, text.size());
    if (v == "1" || v == "on" || v == "true" || v == "yes") return true;
    if (v == "0" || v == "off" || v == "false" || v == "no") return false;
    return std::nullopt;
}

// The environment's switch: `fallback` when unset, empty or not an on/off value (which is said once on stderr).
inline bool env_switch(const char* name, bool fallback = false) {
    const char* text = std::getenv(name);
    if (!text || !*text) return fallback;
    if (const auto on = parse_switch(text)) return *on;
    std::fprintf(stderr, "%s=%s isn't 1/on/true/yes or 0/off/false/no: %s\n", name, text, fallback ? "on" : "off");
    return fallback;
}

}  // namespace qilin::rt
