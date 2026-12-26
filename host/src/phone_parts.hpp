// What a phone or tablet has of a controller of its own, for a game played with the controls on its screen: the motor and
// the motion sensors, through SDL. Either may be missing.
#pragma once

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

#include "qilin/host/pad.hpp"
#include "qilin/host/phone_motion.hpp"
#include "qilin/host/rumble.hpp"

namespace qilin::host {

using Say = void (*)(const char* format, ...);

// The phone's own motor, for a game played with the sticks and buttons on its screen. Opened at the first rumble; a
// tablet without one is asked once.
class PhoneRumble {
public:
    explicit PhoneRumble(Say say) : say_(say) {}
    PhoneRumble(const PhoneRumble&) = delete;
    PhoneRumble& operator=(const PhoneRumble&) = delete;
    ~PhoneRumble() {
        if (haptic_) SDL_CloseHaptic(haptic_);
        if (started_) SDL_QuitSubSystem(SDL_INIT_HAPTIC);
    }
    void update(uint64_t now, uint16_t low, uint16_t high) {
        if (!(low || high) && !haptic_) return;
        if (!asked_) open();
        if (!haptic_) return;
        output_.update(now, low, high, [this](uint16_t l, uint16_t h) {
            if (!l && !h) return SDL_StopHapticRumble(haptic_);
            // One motor for the two (each asked for less than it needs to be felt was raised to that already).
            return SDL_PlayHapticRumble(haptic_, float(std::max(l, h)) / 65535.0f, 250);
        });
    }

private:
    void open() {
        asked_ = true;
        started_ = SDL_InitSubSystem(SDL_INIT_HAPTIC);
        int n = 0;
        SDL_HapticID* ids = started_ ? SDL_GetHaptics(&n) : nullptr;
        for (int i = 0; i < n && !haptic_; ++i) {
            haptic_ = SDL_OpenHaptic(ids[i]);
            if (haptic_ && !SDL_InitHapticRumble(haptic_)) SDL_CloseHaptic(std::exchange(haptic_, nullptr));
        }
        SDL_free(ids);
        say_("rumble: %s", haptic_ ? "the device's own motor plays it while no controller is connected"
                                   : "this device has no motor of its own");
    }
    Say say_;
    SDL_Haptic* haptic_ = nullptr;
    bool asked_ = false, started_ = false;
    RumbleOutput output_;
};

// The device's own motion sensors, on only while the controls on its screen are played with (they cost battery).
class PhoneMotion {
public:
    explicit PhoneMotion(Say say) : say_(say) {}
    PhoneMotion(const PhoneMotion&) = delete;
    PhoneMotion& operator=(const PhoneMotion&) = delete;
    ~PhoneMotion() {
        want(false);
        if (started_) SDL_QuitSubSystem(SDL_INIT_SENSOR);
    }
    void want(bool on) {
        if (on == wanted_) return;
        wanted_ = on;
        readings_.clear();
        clock_ = {};
        accel_ready_ = false;
        if (!on) {
            if (accel_) SDL_CloseSensor(std::exchange(accel_, nullptr));
            if (gyro_) SDL_CloseSensor(std::exchange(gyro_, nullptr));
            return;
        }
        if (!started_ && !(started_ = SDL_InitSubSystem(SDL_INIT_SENSOR))) return;
        int n = 0;
        SDL_SensorID* ids = SDL_GetSensors(&n);
        for (int i = 0; i < n; ++i) {
            const SDL_SensorType type = SDL_GetSensorTypeForID(ids[i]);
            if (type == SDL_SENSOR_ACCEL && !accel_) accel_ = SDL_OpenSensor(ids[i]);
            if (type == SDL_SENSOR_GYRO && !gyro_) gyro_ = SDL_OpenSensor(ids[i]);
        }
        SDL_free(ids);
        if (!on_()) {  // (one alone aims badly: the controls' right stick does it then)
            if (accel_) SDL_CloseSensor(std::exchange(accel_, nullptr));
            if (gyro_) SDL_CloseSensor(std::exchange(gyro_, nullptr));
        }
        if (!std::exchange(said_, true))
            say_("motion: %s", on_() ? "the device's own sensors, while no controller is connected"
                                     : "this device has no gyroscope and accelerometer of its own");
    }
    bool on() const { return on_(); }
    void event(const SDL_SensorEvent& e, uint64_t polled) {
        const bool accel = accel_ && e.which == SDL_GetSensorID(accel_), gyro = gyro_ && e.which == SDL_GetSensorID(gyro_);
        if ((!accel && !gyro) || !std::all_of(e.data, e.data + 3, [](float v) { return std::isfinite(v); })) return;
        const SDL_DisplayID screen = SDL_GetPrimaryDisplay();
        const int quarters = phone_quarters(quarter(SDL_GetCurrentDisplayOrientation(screen)), quarter(SDL_GetNaturalDisplayOrientation(screen)));
        const float device[3] = {e.data[0], e.data[1], e.data[2]};
        if (accel) {
            phone_to_pad(quarters, device, latest_.accel);
            accel_ready_ = true;
        } else if (accel_ready_) {
            phone_to_pad(quarters, device, latest_.gyro);
            latest_.ns = clock_.advance(e.timestamp ? e.timestamp : polled);
            // (No controller has these numbers. One for each way it is held: turned over, the picture turns with it, and
            // the way it points is found anew instead of being half a turn off.)
            latest_.device = ~0u - uint32_t(quarters);
            if (readings_.size() >= 200) readings_.erase(readings_.begin());
            readings_.push_back(latest_);
        }
    }
    void take(std::vector<MotionReading>& out, size_t limit) {
        if (limit) out.swap(readings_);
        if (out.size() > limit) out.erase(out.begin(), out.end() - std::ptrdiff_t(limit));
        readings_.clear();
    }

private:
    bool on_() const { return accel_ && gyro_; }
    static int quarter(SDL_DisplayOrientation o) {
        switch (o) {
        case SDL_ORIENTATION_LANDSCAPE: return 1;
        case SDL_ORIENTATION_PORTRAIT_FLIPPED: return 2;
        case SDL_ORIENTATION_LANDSCAPE_FLIPPED: return 3;
        case SDL_ORIENTATION_PORTRAIT: return 0;
        default: return -1;
        }
    }
    Say say_;
    SDL_Sensor *accel_ = nullptr, *gyro_ = nullptr;
    bool wanted_ = false, started_ = false, said_ = false, accel_ready_ = false;
    MotionReading latest_;
    PhoneClock clock_;
    std::vector<MotionReading> readings_;
};

}  // namespace qilin::host
