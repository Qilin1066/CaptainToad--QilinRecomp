// The program's main thread with the host layer: the window, the renderer's replay and the controllers. The game's
// threads never touch the Display: input is read here after each poll and handed over under a lock, and rumble
// goes the other way.
#include "host_loop.hpp"

#include <array>
#include <cstdlib>
#include <mutex>
#include <utility>
#include <vector>

#include <nx/pacing/pacing.hpp>
#include <nx/render/render.hpp>
#include <nx/runtime.h>
#include <qilin/host/display.hpp>

#if TOAD_HID
#include <nx/hid/hid.hpp>
#endif
#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif

namespace nx {

namespace {

#if TOAD_HID
constexpr int kPlayers = 4;

class DisplayPads final : public hid::PadSource {
public:
    // Main thread, after Display::poll.
    void sample(qilin::host::Display& d) {
        std::array<qilin::host::PadState, kPlayers> pads;
        std::array<bool, kPlayers> connected{};
        std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion;
        for (int k = 0; k < kPlayers; k++) {
            pads[k] = d.pad_state(k);
            connected[k] = k == 0 || d.pad_connected(k);
            motion[k] = d.take_motion(k);
        }
        float mx = 0, my = 0;
        const bool has_mouse = d.mouse_moved(mx, my);
        const bool left = (d.buttons() & qilin::host::kPadClick) != 0;
        const bool focused = d.focused();
        std::array<bool, kPlayers> rumble;
        {
            std::lock_guard lk(lock_);
            pads_ = pads, connected_ = connected;
            for (int k = 0; k < kPlayers; k++)
                motion_[k].insert(motion_[k].end(), motion[k].begin(), motion[k].end());
            if (has_mouse) mouse_x_ = mx, mouse_y_ = my, has_mouse_ = true;
            left_ = left, focused_ = focused;
            rumble = rumble_;
        }
        for (int k = 0; k < kPlayers; k++)
            if (rumble[k] != rumbling_[k]) d.rumble_pad(k, rumbling_[k] = rumble[k]);
    }

    qilin::host::PadState pad(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers ? pads_[player] : qilin::host::PadState{};
    }
    bool touch(float&, float&) const override { return false; }
    void rumble(int player, float lo, float hi) override {
        std::lock_guard lk(lock_);
        if (player >= 0 && player < kPlayers) rumble_[player] = lo > 0.2f || hi > 0.2f;
    }
    std::vector<qilin::host::MotionReading> take_motion(int player) override {
        std::lock_guard lk(lock_);
        if (player < 0 || player >= kPlayers) return {};
        return std::exchange(motion_[player], {});
    }
    bool connected(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers && connected_[player];
    }
    bool mouse(float& x, float& y, bool& left, bool& right) const override {
        std::lock_guard lk(lock_);
        x = mouse_x_, y = mouse_y_, left = left_, right = false;
        return has_mouse_;
    }
    bool focused() const override {
        std::lock_guard lk(lock_);
        return focused_;
    }

private:
    mutable std::mutex lock_;
    std::array<qilin::host::PadState, kPlayers> pads_{};
    std::array<bool, kPlayers> connected_{true};
    std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion_;
    float mouse_x_ = 0, mouse_y_ = 0;
    bool has_mouse_ = false, left_ = false, focused_ = true;
    std::array<bool, kPlayers> rumble_{};
    std::array<bool, kPlayers> rumbling_{};  // main thread only
};
#endif

}  // namespace

void host_loop(const HostOptions& options) {
#if TOAD_REPLAY
    replay::set_log([](const char* line) { log("%s", line); });
    if (!replay::start_from_env()) std::_Exit(2);
    const bool replaying = replay::active();
    pacing::set_fixed_time(replaying);  // the engine's steps by the frame grid, not the clock
#else
    const bool replaying = false;
#endif
    qilin::host::Display::Options o;
    o.headless = options.headless;
#if TOAD_REPLAY
    o.headless = o.headless || replay::headless();
#endif
    if (options.width && options.height) o.width = options.width, o.height = options.height;
    qilin::host::Display display(o);
    render::attach(display);
#if TOAD_HID
    static DisplayPads pads;
    hid::PadSource* source = &pads;
#if TOAD_REPLAY
    if (replaying) {  // the script's controllers, and nothing of the host's mapped on top
        source = replay::pad_source();
        hid::Config config = hid::config();
        config.stick_pointer = false, config.mouse_gyro = false;
        hid::set_config(config);
    }
#endif
    hid::set_pad_source(source);
#endif
#if TOAD_REPLAY
    replay::attach_display();
#endif
    if (options.start) options.start();
    while (display.poll()) {
#if TOAD_HID
        if (!replaying) pads.sample(display);
#endif
        render::pump_wait(1000);  // up to 1 ms for the game's next work, then poll the window again
#if TOAD_REPLAY
        replay::shown(render::presented(), [&] { return display.read_back(); }, o.width, o.height);
        if (replay::finished()) std::_Exit(0);
#endif
    }
    (void)replaying;
    log("host: the window was closed");
    std::_Exit(0);  // the game's threads are still running: no destructors
}

}  // namespace nx
