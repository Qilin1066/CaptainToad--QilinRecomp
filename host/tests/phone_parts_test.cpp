// phone_parts.hpp: a phone's own motor and motion sensors, and tablets without them. SDL's side is a stand-in here.
#include "../src/phone_parts.hpp"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

// What the device has, and what was asked of it.
static bool g_haptic_starts = true, g_rumbles = true;
static std::vector<SDL_SensorType> g_sensors;
static int g_haptics = 1, g_haptics_open, g_sensors_open, g_listed, g_played, g_stopped, g_inits, g_quits, g_freed;
static float g_strength;
static std::string g_said;

extern "C" {
bool SDLCALL SDL_InitSubSystem(SDL_InitFlags flags) { return flags == SDL_INIT_HAPTIC && !g_haptic_starts ? false : (++g_inits, true); }
void SDLCALL SDL_QuitSubSystem(SDL_InitFlags) { ++g_quits; }
void SDLCALL SDL_free(void* p) { if (p) ++g_freed; std::free(p); }
SDL_HapticID* SDLCALL SDL_GetHaptics(int* n) {
    ++g_listed, *n = g_haptics;
    return static_cast<SDL_HapticID*>(std::calloc(size_t(g_haptics) + 1, sizeof(SDL_HapticID)));
}
SDL_Haptic* SDLCALL SDL_OpenHaptic(SDL_HapticID) { return ++g_haptics_open, reinterpret_cast<SDL_Haptic*>(&g_haptics); }
void SDLCALL SDL_CloseHaptic(SDL_Haptic*) { --g_haptics_open; }
bool SDLCALL SDL_InitHapticRumble(SDL_Haptic*) { return g_rumbles; }
bool SDLCALL SDL_PlayHapticRumble(SDL_Haptic*, float strength, Uint32) { return ++g_played, g_strength = strength, true; }
bool SDLCALL SDL_StopHapticRumble(SDL_Haptic*) { return ++g_stopped, true; }
SDL_SensorID* SDLCALL SDL_GetSensors(int* n) {
    *n = int(g_sensors.size());
    auto* ids = static_cast<SDL_SensorID*>(std::calloc(g_sensors.size() + 1, sizeof(SDL_SensorID)));
    for (size_t i = 0; ids && i < g_sensors.size(); ++i) ids[i] = SDL_SensorID(i + 1);
    return ids;
}
SDL_SensorType SDLCALL SDL_GetSensorTypeForID(SDL_SensorID id) { return g_sensors[id - 1]; }
static SDL_SensorID g_ids[8] = {0, 1, 2, 3, 4, 5, 6, 7};
SDL_Sensor* SDLCALL SDL_OpenSensor(SDL_SensorID id) { return ++g_sensors_open, reinterpret_cast<SDL_Sensor*>(&g_ids[id]); }
void SDLCALL SDL_CloseSensor(SDL_Sensor*) { --g_sensors_open; }
SDL_SensorID SDLCALL SDL_GetSensorID(SDL_Sensor* s) { return *reinterpret_cast<SDL_SensorID*>(s); }
SDL_DisplayID SDLCALL SDL_GetPrimaryDisplay(void) { return 1; }
SDL_DisplayOrientation SDLCALL SDL_GetCurrentDisplayOrientation(SDL_DisplayID) { return SDL_ORIENTATION_LANDSCAPE; }
SDL_DisplayOrientation SDLCALL SDL_GetNaturalDisplayOrientation(SDL_DisplayID) { return SDL_ORIENTATION_PORTRAIT; }
}

static int failures = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}
static void say(const char* format, ...) {
    char line[256];
    va_list a;
    va_start(a, format);
    std::vsnprintf(line, sizeof line, format, a);
    va_end(a);
    g_said += line;
    g_said += '\n';
}

using namespace qilin::host;

static SDL_SensorEvent reading(SDL_SensorID which, float x, uint64_t ns) {
    SDL_SensorEvent e{};
    e.which = which, e.data[0] = x, e.timestamp = ns;
    return e;
}

int main() {
    {  // A phone with a motor: opened at the first rumble only, stopped once.
        PhoneRumble rumble(say);
        rumble.update(0, 0, 0);
        check(!g_listed && !g_inits, "no motor is looked for before the first rumble");
        rumble.update(10, 0x4000, 0x8000);
        check(g_haptics_open == 1 && g_played == 1 && g_strength > 0.49f && g_strength < 0.51f, "the stronger of the two motors");
        rumble.update(20, 0, 0), rumble.update(30, 0, 0);
        check(g_stopped == 1, "stopped, and then left alone");
    }
    check(!g_haptics_open && g_inits == g_quits, "the motor is given back");

    // Tablets: none listed, one that can't rumble, no service at all. Asked once each, and the game goes on.
    for (int kind = 0; kind < 3; ++kind) {
        g_haptics = kind == 0 ? 0 : 1, g_rumbles = kind != 1, g_haptic_starts = kind != 2;
        g_listed = g_played = g_stopped = 0;
        g_said.clear();
        PhoneRumble rumble(say);
        for (uint64_t now = 0; now < 1000; now += 16) rumble.update(now, now % 64 ? 0xFFFF : 0, 0);
        check(g_listed <= 1 && !g_played && !g_stopped && !g_haptics_open, "without a motor nothing is played, and it is asked once");
        check(g_said == "rumble: this device has no motor of its own\n", "said once");
    }
    check(g_inits == g_quits, "the service is given back");

    // No sensors, or one of the two only: nothing stays open, readings of others are passed over.
    for (const std::vector<SDL_SensorType>& has : {std::vector<SDL_SensorType>{}, {SDL_SENSOR_ACCEL}, {SDL_SENSOR_GYRO}, {SDL_SENSOR_UNKNOWN}}) {
        g_sensors = has;
        g_said.clear();
        PhoneMotion motion(say);
        motion.want(true), motion.want(true);
        check(!motion.on() && !g_sensors_open, "without both sensors none runs");
        motion.event(reading(1, 1, 5), 5);
        std::vector<MotionReading> out;
        motion.take(out, 100);
        check(out.empty(), "and there are no readings");
        motion.want(false), motion.want(true);
        check(g_said == "motion: this device has no gyroscope and accelerometer of its own\n", "said once");
    }

    // Both: on only while wanted (they cost battery), one of each.
    g_sensors = {SDL_SENSOR_GYRO, SDL_SENSOR_ACCEL, SDL_SENSOR_GYRO};
    {
        PhoneMotion motion(say);
        check(!motion.on() && !g_sensors_open, "off until wanted");
        motion.want(true);
        check(motion.on() && g_sensors_open == 2, "on");
        std::vector<MotionReading> out;
        motion.event(reading(1, 1, 1'000'000), 0);
        motion.take(out, 100);
        check(out.empty(), "no turning before it is known which way is down");
        motion.event(reading(2, 9.8f, 1'500'000), 0), motion.event(reading(1, 1, 2'000'000), 0), motion.event(reading(3, 1, 2'500'000), 0);
        motion.event(reading(1, NAN, 3'000'000), 0);
        motion.take(out, 100);
        check(out.size() == 1, "one reading for one turn of its gyroscope");
        for (uint64_t k = 0; k < 500; ++k) motion.event(reading(1, 1, 4'000'000 + k * 5'000'000), 0);
        out.clear();
        motion.take(out, 1000);
        check(out.size() == 200, "readings nobody takes don't pile up");
        motion.want(false);
        check(!motion.on() && !g_sensors_open, "off again");
        motion.want(true);
    }
    check(!g_sensors_open && g_inits == g_quits, "and given back");
    if (!failures) std::puts("phone parts: ok");
    return failures ? 1 : 0;
}
