// One monotonic timeline for a controller's motion readings: some leave out the sensor's own time, and in others the
// accelerometer's and the gyroscope's come from different clocks.
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace qilin::host {

struct MotionClock {
    uint64_t time = 0;
    uint64_t last_event = 0;
    uint64_t last_sensor = 0;
    bool last_gyro = false;

    // The reading's time, from when its event came and the sensor's own time (0: none), all in nanoseconds.
    uint64_t advance(uint64_t event, uint64_t sensor, bool gyro) {
        constexpr uint64_t kMaxSensorStep = 100'000'000;
        if (!time) {
            time = std::max(event, uint64_t{1});
        } else {
            const uint64_t host_step = event > last_event ? event - last_event : 0;
            const bool hardware_step = last_gyro == gyro && last_sensor && sensor >= last_sensor &&
                                       sensor - last_sensor <= kMaxSensorStep;
            const uint64_t step = hardware_step ? sensor - last_sensor : host_step;
            time += std::min(step, std::numeric_limits<uint64_t>::max() - time);
        }
        last_event = std::max(last_event, event);
        last_sensor = sensor;
        last_gyro = gyro;
        return time;
    }
};

}  // namespace qilin::host
