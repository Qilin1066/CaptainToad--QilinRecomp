// Frames that don't get as far as the window, for the log: each miss costs
// one frame's picture and is nothing by itself, but a window that stayed
// empty because every frame missed left no word of why.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>

namespace qilin::host {

// The game making no new picture of its own for ten seconds while nothing holds it (stuck, or a long load): said once,
// and when it goes on. Only for the log.
class PictureWatch {
public:
    using Time = std::chrono::steady_clock::time_point;
    // Once a pass: `pictures` counts the game's own; `held`: paused, or the window out of use. A line for the log, or "".
    std::string look(Time now, uint64_t pictures, bool held) {
        // (A look five seconds and more after the last: the computer slept, or the program was stopped, not the game.)
        const bool away = known_ && now - looked_ > std::chrono::seconds(5);
        looked_ = now;
        if (!known_ || away || held || pictures != pictures_) {
            const double s = std::chrono::duration<double>(now - since_).count();
            const bool again = std::exchange(told_, false) && pictures != pictures_;
            known_ = true, pictures_ = pictures, since_ = now;
            if (!again) return {};
            char line[96];
            std::snprintf(line, sizeof line, "the game draws again, after %.0f s without a new picture", s);
            return line;
        }
        if (told_ || now - since_ < std::chrono::seconds(10)) return {};
        told_ = true;
        return "the game has made no new picture for 10 s (stuck, or a long load)";
    }

    bool told() const { return told_; }  // it said that no picture came, and none has since

private:
    bool known_ = false, told_ = false;
    uint64_t pictures_ = 0;
    Time since_{}, looked_{};
};

class ShowWatch {
public:
    using Time = std::chrono::steady_clock::time_point;
    // A frame was handed to the display. Returns a line for the log, or "".
    std::string shown(Time now) {
        const bool told = std::exchange(told_, false);
        const double s = std::chrono::duration<double>(now - since_).count();
        missing_ = false, wait_ = kFirstWait;
        if (!told) return {};
        char line[96];
        std::snprintf(line, sizeof line, "frames reach the window again, after %.1f s", s);
        return line;
    }
    // One wasn't, and why. Said once it has lasted three seconds, five times a run.
    std::string missed(Time now, const std::string& why) {
        if (!std::exchange(missing_, true)) since_ = now, remake_at_ = now + wait_;
        if (told_ || said_ >= 5 || now - since_ < std::chrono::seconds(3)) return {};
        told_ = true, ++said_;
        return "no frame has reached the window for 3 s: " + why;
    }
    // Nothing is to be shown (minimised): no miss.
    void idle() { missing_ = told_ = false, wait_ = kFirstWait; }
    // The display hands no image back: after two seconds the swapchain is
    // worth making again, then after twice as long each time, a minute at most.
    bool remake(Time now) {
        if (!missing_ || now < remake_at_) return false;
        wait_ = std::min<std::chrono::seconds>(2 * wait_, std::chrono::seconds(60));
        remake_at_ = now + wait_;
        return true;
    }
    // A swapchain was made again at the size it had. Twenty within five
    // seconds: the display refuses each as soon as it's made (said once).
    std::string made_again(Time now, const std::string& why) {
        if (now - made_since_ > std::chrono::seconds(5)) made_since_ = now, made_ = 0;
        if (++made_ != 20 || std::exchange(made_said_, true)) return {};
        return "the window's images were made again 20 times in 5 s at the same size (last answer: " + why + ")";
    }

private:
    static constexpr std::chrono::seconds kFirstWait{2};
    bool missing_ = false, told_ = false, made_said_ = false;
    Time since_{}, remake_at_{}, made_since_{};
    std::chrono::seconds wait_ = kFirstWait;
    uint32_t said_ = 0, made_ = 0;
};

// How long something has gone on failing, counting only while it is tried: a break of two seconds or
// more (the window minimised, the PC asleep) starts the time anew. One refused try, a minute away from
// the game and one more refused would else have ended the game as if it had been refused for a minute.
class FailingFor {
public:
    using Time = std::chrono::steady_clock::time_point;
    std::chrono::steady_clock::duration failed(Time now) {
        if (!since_ || now - last_ > std::chrono::seconds(2)) since_ = now;
        last_ = now;
        return now - *since_;
    }
    void worked() { since_.reset(); }

private:
    std::optional<Time> since_;
    Time last_{};
};

// Whether a window whose surface offers no pixel format is asked once more: three times at the start of a program; for
// ten seconds where pictures were shown in it before and the device was made anew (a driver being changed).
inline bool ask_format_again(bool drawn_before, int asked, std::chrono::steady_clock::duration trying) {
    return asked < 3 || (drawn_before && trying < std::chrono::seconds(10));
}

}  // namespace qilin::host
