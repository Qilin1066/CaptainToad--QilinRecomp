#pragma once
// Where the time from the program's first moment to the game's first picture goes, for one line of the log.
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace nx {

class StartTimes {
public:
    using Clock = std::chrono::steady_clock;
    explicit StartTimes(Clock::time_point began) : began_(began), last_(began) {}

    // Everything since the last call was `what`. The same name again (one after the other or not) adds up.
    void done(const char* what, Clock::time_point now = Clock::now()) {
        const double ms = std::chrono::duration<double, std::milli>(now - std::exchange(last_, now)).count();
        for (auto& [name, sum] : parts_)
            if (name == what) {
                sum += ms;
                return;
            }
        parts_.emplace_back(what, ms);
    }
    // "2.31 s: the settings 4 ms, ..., the game itself 1500 ms": the parts of a millisecond and more, in their order.
    std::string line(const char* rest, Clock::time_point now = Clock::now()) {
        done(rest, now);
        char number[32];
        std::snprintf(number, sizeof number, "%.2f s", std::chrono::duration<double>(now - began_).count());
        std::string out = number;
        const char* between = ": ";
        for (const auto& [name, ms] : parts_) {
            if (ms < 1) continue;
            std::snprintf(number, sizeof number, " %.0f ms", ms);
            out += std::exchange(between, ", ") + name + number;
        }
        return out;
    }

private:
    Clock::time_point began_, last_;
    std::vector<std::pair<std::string, double>> parts_;
};

}  // namespace nx
