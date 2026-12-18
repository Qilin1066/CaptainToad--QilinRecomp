// The on/off environment variables' reading (qilin/rt/options.hpp parse_switch, env_switch): the words players use
// for on and off, in any case and with spaces around, are read; anything else is no answer, and env_switch then
// keeps the fallback (TOAD_AUDIO_TRACE=false turned the trace on, and TOAD_HANDHELD took only "1").
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#include "qilin/rt/options.hpp"

namespace {

int failures = 0;

void expect(const char* text, std::optional<bool> want) {
    if (qilin::rt::parse_switch(text) != want) {
        std::fprintf(stderr, "FAIL: \"%s\"\n", text);
        failures++;
    }
}

void set(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (*value) setenv(name, value, 1); else unsetenv(name);
#endif
}

}  // namespace

int main() {
    for (const char* on : {"1", "on", "ON", "true", "True", "yes", " yes ", "Yes"}) expect(on, true);
    for (const char* off : {"0", "off", "Off", "false", "FALSE", "no", " no"}) expect(off, false);
    for (const char* neither : {"", "2", "maybe", "onn", "yess", "truee", "-1", "enabled"}) expect(neither, std::nullopt);

    set("TOAD_SWITCH_TEST", "false");
    if (qilin::rt::env_switch("TOAD_SWITCH_TEST", true)) std::fprintf(stderr, "FAIL: false read as on\n"), failures++;
    set("TOAD_SWITCH_TEST", "on");
    if (!qilin::rt::env_switch("TOAD_SWITCH_TEST")) std::fprintf(stderr, "FAIL: on read as off\n"), failures++;
    set("TOAD_SWITCH_TEST", "sometimes");  // said, and the fallback kept
    if (!qilin::rt::env_switch("TOAD_SWITCH_TEST", true) || qilin::rt::env_switch("TOAD_SWITCH_TEST", false))
        std::fprintf(stderr, "FAIL: an unknown value didn't keep the fallback\n"), failures++;
    set("TOAD_SWITCH_TEST", "");
    if (qilin::rt::env_switch("TOAD_SWITCH_TEST") || !qilin::rt::env_switch("TOAD_SWITCH_TEST", true))
        std::fprintf(stderr, "FAIL: unset didn't keep the fallback\n"), failures++;

    if (failures) return 1;
    std::puts("switch test: ok");
    return 0;
}
