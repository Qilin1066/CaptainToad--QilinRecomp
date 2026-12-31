// The program's main thread with the host layer: the window, the renderer's replay and the controllers. The game's
// threads never touch the Display: input is read here after each poll and handed over under a lock, and rumble
// goes the other way.
#include "host_loop.hpp"
#include "mod_files.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <functional>
#include <filesystem>
#include <future>
#include <memory>
#include <new>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <nx/fsr3_config.hpp>
#include <nx/pacing/pacing.hpp>
#include <nx/render/render.hpp>
#include <nx/runtime.h>
#include <qilin/fill.hpp>
#include <qilin/host/capture.hpp>
#include <qilin/host/display.hpp>
#include <qilin/host/game_mode.hpp>
#include <qilin/host/heat.hpp>
#include <qilin/host/image.hpp>
#include <qilin/host/paths.hpp>
#include <qilin/host/press_latch.hpp>
#include <qilin/host/quit_request.hpp>
#include <qilin/host/show_watch.hpp>
#include <qilin/host/start_again.hpp>
#include <qilin/host/start_mark.hpp>
#include <qilin/host/vulkan.hpp>
#include <qilin/host/writes_under_way.hpp>
#include <qilin/path.hpp>
#include <qilin/rt/file.hpp>
#include <qilin/rt/game_priority.hpp>
#include <qilin/rt/long_frame.hpp>
#include <qilin/rt/options.hpp>

#if defined(__ANDROID__)
#include <jni.h>
#include <malloc.h>
#endif
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_platform.h>

#if TOAD_HID
#include <nx/hid/hid.hpp>
#endif
#if TOAD_REPLAY
#include <nx/replay/replay.hpp>
#endif
#if TOAD_GAME
#include <nx/game/overrides.h>
#endif
#if TOAD_AUDIO
#include <memory>

#include <nx/audio/hle.h>
#include <qilin/host/audio.hpp>
#include <SDL3/SDL_hints.h>
#endif
#if TOAD_SETTINGS_APPLY
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>

#include <nx/settings/apply.hpp>
#endif
#if TOAD_SETTINGS_MENU
#include <nx/settings/menu.hpp>
#include <nx/settings/menu_text.hpp>
#endif
#if TOAD_SAVE
#include <nx/save/commit.hpp>
#include <nx/save/import.hpp>
#include <nx/save/players.hpp>
#if TOAD_SAVE_ASK
#include <nx/save/ask.hpp>
#endif
#endif

#if TOAD_RENDER
#include <nx/render/pipelines.hpp>
#endif
#if TOAD_REPLAY && TOAD_RENDER
#include <nx/render/pipelines.hpp>
#endif
#if TOAD_POST && TOAD_RENDER
#include <memory>

#include <nx/post/post.hpp>
#include <nx/render/present.hpp>
#endif

#include "driver_ahead.hpp"
#include "nvn/nvn.hpp"
#include "last_stop.hpp"
#include "player_notices.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "start_times.hpp"
#include "guest_sched.h"

namespace nx {

bool fs_hold_for_exit(int ms);  // hle_fs.cpp
bool fs_files_awaited();
#if TOAD_SAVE
save::Result fs_backup_save(int ms);
std::optional<int> fs_add_player(int ms, bool copy, std::string& error);
#endif
void fs_choose_mods(std::vector<std::string> off, std::vector<std::string> order);
std::vector<fs_guest::ModFiles::Mod> fs_mods();

namespace {

const auto kProgramBegan = StartTimes::Clock::now();  // (as good as: before main)

// No memory for what a picture needs (std::bad_alloc), told as a Vulkan call would.
const qilin::host::DeviceLost kNoMemory{"operator new", VK_ERROR_OUT_OF_HOST_MEMORY};

// While it lives: the program ends with `why` once `seconds` have gone by. For calls into a driver that may never come
// back, with a picture that stands still and no word of why.
class LongestWait {
public:
    LongestWait(int seconds, std::string why) : state_(std::make_shared<State>()) {
        try {
            std::thread([state = state_, seconds, text = std::move(why)] {
                std::unique_lock lock(state->mutex);
                // (Counted by the second: the time the computer sleeps in between is none of it.)
                for (int k = 0; k < seconds; ++k)
                    if (state->wake.wait_for(lock, std::chrono::seconds(1), [&] { return state->over; })) return;
                lock.unlock();
                fatal("%s", text.c_str());
            }).detach();
        } catch (const std::system_error&) {  // (no thread to be had: without it, then)
        }
    }
    ~LongestWait() {
        const std::lock_guard lock(state_->mutex);
        state_->over = true;
        state_->wake.notify_all();
    }
    LongestWait(const LongestWait&) = delete;
    LongestWait& operator=(const LongestWait&) = delete;

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        bool over = false;
    };
    std::shared_ptr<State> state_;
};

#if TOAD_HID
constexpr int kPlayers = 4;
// The settings' bindings: a controller's state and the keyboard (null: none held) to the game's pad.
// Told each time the pads are read what the first player holds (null: the game gets no input now), for the controls
// that are the program's.
using HeldFn = std::function<void(const qilin::host::PadState* pad, const bool* keys, int key_count)>;
using RemapFn = std::function<qilin::host::PadState(const qilin::host::PadState& pad, const bool* keys, int key_count)>;

// A controller's (SDL's number) buttons as the game may see them.
using ButtonFilter = std::function<uint32_t(uint32_t id, uint32_t buttons)>;

class DisplayPads final : public hid::PadSource {
public:
    // Main thread, after Display::poll. `remap`: the settings' bindings for the first player (null: the host's).
    // `idle`: the game gets no input (the menu is open). `shown`: which of a pad's buttons the game sees (all).
    bool sample(qilin::host::Display& d, const RemapFn& remap, bool idle, const ButtonFilter& shown = {},
                const HeldFn& held_now_fn = {}) {
        std::array<qilin::host::PadState, kPlayers> pads;
        std::array<bool, kPlayers> connected{};
        constexpr size_t kMotionBacklog = 200;
        qilin::host::PadState first_pad;
        int key_count = 0;
        const bool* keys = d.keys_down(key_count);
        const bool focused = d.focused();
        if (idle || !focused) wait_control_release_ = true;
        const bool blocked = wait_control_release_;
        const uint32_t held = d.buttons();
        float tx = 0, ty = 0;
        const bool has_touch = d.touch(tx, ty);
        bool active = held || has_touch || (blocked && keys && std::any_of(keys, keys + key_count, [](bool down) { return down; }));
        const auto moved = [](float x, float y) { return x * x + y * y > 0.10f * 0.10f; };
        for (int k = 0; k < kPlayers; k++) {
            const auto held_now = d.pad_state(k);
            auto raw = held_now;
            if (shown && !blocked) raw.buttons = shown(d.pad_id(k), raw.buttons);
            if (k == 0) first_pad = raw;
            pads[k] = blocked ? qilin::host::PadState{} : k == 0 && remap ? remap(raw, keys, key_count) : raw;
            connected[k] = k == 0 || d.pad_connected(k);
            d.take_motion(k, motion_batch_[k], blocked ? 0 : kMotionBacklog);
            if (blocked) {
                active |= held_now.buttons || moved(raw.left_x, raw.left_y) || moved(raw.right_x, raw.right_y) ||
                          raw.left_trigger > 0.10f || raw.right_trigger > 0.10f;
            }
        }
        if (held_now_fn) held_now_fn(blocked ? nullptr : &first_pad, keys, key_count);
        // The controller drawn over the picture is the game's own already: past the bindings, whatever they are.
        if (qilin::host::TouchControls& drawn = d.touch_controls(); drawn.shown()) {
            active |= drawn.active();
            qilin::host::PadState unseen;  // (a tap while the game gets no input isn't kept for later)
            drawn.add_to(blocked ? unseen : pads[0]);
        }
        const bool phone = d.device_motion();  // (the phone in the player's hands)
        hid::motion_of_this_device(phone);
        if (phone && !blocked) pads[0].motion = true;
        // For two players with one controller: the keyboard alone and that controller alone (hid::Config::
        // keyboard_player; the bindings need the settings).
        qilin::host::PadState keyboard, controller;
        // (At most a second and a half: a worn stick or trigger that never comes back to rest, or a key held for
        // another program, kept the game without input for good after the menu.)
        const auto now = std::chrono::steady_clock::now();
        if (idle || !focused) released_by_ = now + std::chrono::milliseconds(1500);
        else if (!active || now >= released_by_) wait_control_release_ = false;
        const bool can_split = remap && d.pad_connected(0) && !d.pad_connected(1);
        if (can_split && !blocked) {
            keyboard = remap(qilin::host::PadState{}, keys, key_count);
            controller = remap(first_pad, nullptr, 0);
        }
        float mx = 0, my = 0;
        const bool has_mouse = !blocked && d.mouse_moved(mx, my);
        const bool left = !blocked && (held & qilin::host::kPadClick) != 0;
        const bool right = !blocked && (held & qilin::host::kPadMouseRight) != 0;
#if TOAD_GAME
        // The mouse already has a system cursor. Only the gamepad's stick pointer needs the game ring.
        if (!blocked && d.pad_connected(0) && hid::stick_pointer_on()) nx::game::note_pointer_activity();
#endif
        std::array<std::array<float, 2>, kPlayers> rumble;
        {
            std::lock_guard lk(lock_);
            const uint64_t at = milliseconds();
            for (size_t k = 0; k < pads.size(); ++k) latch(taps_[k], pads[k], at, blocked);
            latch(taps_[kPlayers], keyboard, at, blocked);
            latch(taps_[kPlayers + 1], controller, at, blocked);
            if (blocked) clicks_.clear();
            else clicks_.sample(uint32_t(left) | uint32_t(right) << 1, at);
            pads_ = pads, connected_ = connected;
            can_split_ = can_split, keyboard_ = keyboard, controller_ = controller;
            for (int k = 0; k < kPlayers; k++) {
                auto& queue = motion_[k];
                if (blocked) {
                    queue.clear();
                    continue;
                }
                auto& batch = motion_batch_[k];
                if (batch.empty()) continue;
                const size_t count = batch.size();
                if (!queue.empty() && queue.back().device != batch.front().device) queue.clear();
                if (queue.empty()) {
                    queue.swap(batch);
                    continue;
                }
                const size_t keep = std::min(queue.size(), kMotionBacklog - count);
                queue.erase(queue.begin(), queue.end() - keep);
                queue.insert(queue.end(), batch.begin(), batch.end());
            }
            if (blocked) has_mouse_ = false;
            if (has_mouse) mouse_x_ = mx, mouse_y_ = my, has_mouse_ = true;
            if (blocked) {
                touch_pending_ = touch_held_ = false;
            } else {
                if (has_touch) {
                    touch_pending_ |= !touch_held_;
                    touch_x_ = tx;
                    touch_y_ = ty;
                }
                touch_held_ = has_touch;
            }
            focused_ = focused;
            rumble = std::exchange(rumble_peak_, rumble_);
        }
        // The host renews short vibration commands and paces failed retries.
        for (int k = 0; k < kPlayers; k++)
            d.rumble_pad(k, blocked ? 0.0f : rumble[size_t(k)][0], blocked ? 0.0f : rumble[size_t(k)][1]);
        return blocked;
    }

    // Nothing held any more, until the next sample. Main thread.
    void let_go() {
        std::lock_guard lk(lock_);
        for (auto& pad : pads_) pad = qilin::host::PadState{.motion = pad.motion};
        keyboard_ = controller_ = {};
        for (auto& taps : taps_) taps.clear();
        clicks_.clear();
        touch_pending_ = touch_held_ = false;
    }

    qilin::host::PadState pad(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers ? with_taps(taps_[size_t(player)], pads_[player]) : qilin::host::PadState{};
    }
    bool touch(float& x, float& y) const override {
        std::lock_guard lk(lock_);
        if (!touch_held_ && !touch_pending_) return false;
        x = touch_x_;
        y = touch_y_;
        touch_pending_ = false;
        return true;
    }
    void rumble(int player, float lo, float hi) override {
        std::lock_guard lk(lock_);
        // As strong as the game asks (it was on, at full strength, above 0.2 and off below: every faint effect lost).
        // The game sends up to 200 values a second and they are passed on once a picture: the strongest since the last
        // time counts, or the short knock of a landing was gone before it was looked at.
        if (player >= 0 && player < kPlayers) {
            auto& peak = rumble_peak_[size_t(player)];
            rumble_[size_t(player)] = {lo, hi};
            peak = {std::max(peak[0], lo), std::max(peak[1], hi)};
        }
    }
    std::vector<qilin::host::MotionReading> take_motion(int player) override {
        std::vector<qilin::host::MotionReading> out;
        drain_motion(player, out);
        return out;
    }
    void drain_motion(int player, std::vector<qilin::host::MotionReading>& out) override {
        std::lock_guard lk(lock_);
        out.clear();
        if (player >= 0 && player < kPlayers && !motion_[player].empty()) motion_[player].swap(out);
    }
    bool connected(int player) const override {
        std::lock_guard lk(lock_);
        return player >= 0 && player < kPlayers && connected_[player];
    }
    bool mouse(float& x, float& y, bool& left, bool& right) const override {
        std::lock_guard lk(lock_);
        const uint32_t clicks = clicks_.read(milliseconds());
        x = mouse_x_, y = mouse_y_, left = clicks & 1, right = clicks & 2;
        return has_mouse_;
    }
    bool split_pad(int player, qilin::host::PadState* out) const override {
        std::lock_guard lk(lock_);
        if (!can_split_) return false;
        if (!out) return true;
        if (player == 0) *out = with_taps(taps_[kPlayers], keyboard_);
        else if (player == 1) *out = with_taps(taps_[kPlayers + 1], controller_);
        else *out = {};
        return true;
    }
    bool focused() const override {
        std::lock_guard lk(lock_);
        return focused_;
    }

private:
    static uint64_t milliseconds() {
        using namespace std::chrono;
        return uint64_t(duration_cast<std::chrono::milliseconds>(steady_clock::now().time_since_epoch()).count());
    }
    static void latch(qilin::host::PressLatch& taps, const qilin::host::PadState& pad, uint64_t at, bool blocked) {
        if (blocked) taps.clear();
        else taps.sample(pad.buttons & ~pad.stick_buttons, at);  // (the stick's own directions aren't presses)
    }
    static qilin::host::PadState with_taps(qilin::host::PressLatch& taps, qilin::host::PadState pad) {
        const uint32_t held = taps.read(milliseconds());
        pad.stick_buttons &= ~held;
        pad.buttons |= held;
        return pad;
    }
    mutable std::mutex lock_;
    // (under lock_) Each player's, then the keyboard's and the controller's alone (split); the mouse's left and right.
    mutable std::array<qilin::host::PressLatch, kPlayers + 2> taps_;
    mutable qilin::host::PressLatch clicks_;
    std::array<qilin::host::PadState, kPlayers> pads_{};
    std::array<bool, kPlayers> connected_{true};
    std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion_;
    std::array<std::vector<qilin::host::MotionReading>, kPlayers> motion_batch_;  // main thread only
    float mouse_x_ = 0, mouse_y_ = 0;
    bool has_mouse_ = false, focused_ = true;
    float touch_x_ = 0, touch_y_ = 0;
    bool touch_held_ = false;
    mutable bool touch_pending_ = false;
    bool can_split_ = false;
    qilin::host::PadState keyboard_{}, controller_{};
    std::array<std::array<float, 2>, kPlayers> rumble_{}, rumble_peak_{};
    bool wait_control_release_ = false;  // main thread only
    std::chrono::steady_clock::time_point released_by_{};
};
#endif

}  // namespace

void host_loop(const HostOptions& options) {
    StartTimes start_times(kProgramBegan);
    start_times.done("the program");
    // The host's fatal errors (a lost GPU, out of device memory, a surface lost for good) into the game's log, as its
    // own are: without this they went to stderr only, which a player's windowed program has nowhere to show.
    qilin::host::set_fatal_handler([](const char* message) { fatal("%s", message); });
    qilin::host::set_log_handler([](const char* line) { log("%s", line); });  // (and what it says as it goes)
#if TOAD_REPLAY
    const bool replaying = replay::active();
    pacing::set_fixed_time(replaying);  // the engine's steps by the frame grid, not the clock
#else
    const bool replaying = false;
#endif
#if TOAD_SETTINGS_APPLY
    // The settings: <data>/captaintoad.ini, with this run's command line and environment over it. A replay takes
    // the defaults (and its overrides): the same run on every machine.
    static settings::Settings base;
    std::vector<std::string> errors;
    std::vector<settings::Problem> problems;
    const settings::Overrides overrides = settings::read_run_overrides(options.args, errors);
    bool writable = false, first_start = false;
    if (replaying) {
        base = settings::default_settings();
    } else {
        settings::Loaded loaded = settings::load_settings(qilin::native_path(options.data));
        for (const std::string& line : loaded.log) log("%s", line.c_str());  // (each says settings: itself)
        problems = std::move(loaded.problems);
        base = std::move(loaded.settings);
        writable = loaded.writable;
        first_start = loaded.first_start;
    }
    for (const std::string& e : errors) log("settings: %s", e.c_str());
    for (const settings::Problem& p : problems) log("settings: %s", p.english().c_str());
    for (const std::string& said : overrides.said) log("settings: this run: %s", said.c_str());
    const settings::Settings started = [&] {
        settings::Settings s = settings::effective(base, overrides);
        // Steam's game mode shows every window over the whole screen: a smaller one was drawn small and enlarged,
        // blurred. The game starts full screen there.
        if (!replaying && qilin::host::steam_game_mode()) s.fullscreen = true;
        return s;
    }();
    set_language(started.language);  // (which fonts the game will ask for)
    // (Ahead of prepare(): what it reads from the disk goes by the mods. The window and the graphics device may take seconds.)
    fs_choose_mods(settings::mods_left_out(started), settings::mods_in_order(started));
#endif
    start_times.done("settings");
    // (Before anything is played: a folder that can't be written, or a full disk, showed only at the first save.)
    const qilin::host::FolderTrouble trouble =
        options.headless ? qilin::host::FolderTrouble{} : qilin::host::folder_trouble(qilin::native_path(options.data), 64u << 20);
    if (trouble.refused) log("host: the data folder can't be written: %s", trouble.why.c_str());
    if (trouble.nearly_full) log("host: only %llu MB free where the saves are", static_cast<unsigned long long>(trouble.left >> 20));
    start_times.done("a look at the data folder");
    if (options.prepare) options.prepare();
    start_times.done("the game's memory");
    qilin::host::Display::Options o;
    o.headless = options.headless;
#if TOAD_HID
    o.native_touch = true;
#endif
#if TOAD_REPLAY
    o.headless = o.headless || replay::headless();
#endif
    if (options.width && options.height) o.width = options.width, o.height = options.height;
#if TOAD_SETTINGS_APPLY
    // The window made full screen (and on its display) at once, as the settings say: its size, and so a wide
    // preset's exact shape (settings.cpp), is known before the game sets up its frame buffers.
    if (!o.headless) {
        o.fullscreen = started.fullscreen, o.monitor = started.monitor;
        if (!replaying && !(options.width && options.height)) {  // (--window-size: that size, where windows go)
            if (started.window_width && started.window_height) o.width = started.window_width, o.height = started.window_height;
            else o.first_size = true;
            o.x = started.window_x, o.y = started.window_y, o.maximized = started.window_maximized;
        }
        if (!replaying && writable) o.controller_history = qilin::native_path(options.data) / "controller-paths";
    }
    // The settings' graphics device (the menu's choice, from the next start): nothing passed it on, so every start
    // took the best-scored device whatever was chosen. (A replay keeps the defaults: the best one.)
    qilin::host::Gpu::prefer(started.gpu);
#endif
    if (!o.headless && !replaying)
        if (const std::string why = qilin::host::begin_start(qilin::native_path(options.data)); !why.empty())
            log("host: other programs' Vulkan overlays are left out of this run: %s", why.c_str());
    std::optional<DriverAhead> driver;
    if (!o.headless) driver.emplace();  // (after begin_start: what it leaves out is read with the driver)
    qilin::host::Display display(o);
    driver.reset();
    start_times.done("window and graphics device");
    {
        // What a report is judged by, without asking back.
        const qilin::host::Gpu& gpu = display.gpu();
        log("host: %s, %d processors, %d MB of memory", SDL_GetPlatform(), SDL_GetNumLogicalCPUCores(), SDL_GetSystemRAM());
        log("host: graphics: %s, %s", gpu.name.c_str(), gpu.driver.c_str());
        std::string layers;
        for (const std::string& layer : gpu.layers) layers += (layers.empty() ? "" : ", ") + layer;
        if (!layers.empty()) log("host: Vulkan layers on this computer: %s", layers.c_str());
        if (!gpu.preferred_why.empty()) log("host: the graphics device chosen in the settings %s", gpu.preferred_why.c_str());
    }
#if TOAD_SETTINGS_APPLY
    {
        std::string changed;
        for (const std::string& line : settings::changed_settings(started)) changed += (changed.empty() ? "" : "; ") + line;
        log("settings: not at their defaults: %s", changed.empty() ? "none" : changed.c_str());
    }
#endif
#if TOAD_POST && TOAD_RENDER
    // The passes between the renderer's present copy and the display: FXAA and the area downscale (runtime/post).
    // The program ends with _Exit: the hooks and the passes are never torn down.
    static std::unique_ptr<post::Post> post_passes = std::make_unique<post::Post>(display.gpu());
    static std::mutex post_lock;
    static post::Options post_options;
    render::set_present_filter([&display](VkCommandBuffer cmd, const render::PresentFrame& f) {
        post::Options opts;
        {
            std::lock_guard lk(post_lock);
            opts = post_options;
        }
        const bool fxaa = opts.anti_aliasing == post::AntiAliasing::fxaa;
        if (!fxaa && !opts.area_downscale) return f;
        const VkExtent2D e = opts.area_downscale ? display.shown_extent(float(f.width) / float(f.height), f.height)
                                                : VkExtent2D{};
        const post::Frame out = post_passes->process(cmd, {f.image, f.view, f.width, f.height, f.format},
                                                     {e.width, e.height}, fxaa, opts.area_downscale);
        return render::PresentFrame{out.image, out.view, out.width, out.height, out.format};
    }, [&display](uint32_t width, uint32_t height, uint32_t lines) {
        std::lock_guard lk(post_lock);
        if (post_options.anti_aliasing == post::AntiAliasing::fxaa) return false;
        if (!post_options.area_downscale) return true;
        const VkExtent2D e = display.shown_extent(float(width) / float(height), lines);
        return width <= e.width && height <= e.height;
    });
    render::set_view_retired([](VkImageView v) { post_passes->forget(v); });
#endif
#if TOAD_REPLAY && TOAD_RENDER
    if (replaying) {  // every draw drawn, whatever the compile threads have built yet: the same picture every run
        render::PipelineOptions po = render::pipeline_options();
        po.missing = render::MissingPipeline::wait;
        po.progress_bar = false;
        render::set_pipeline_options(po);
    }
#endif
#if TOAD_SETTINGS_APPLY && TOAD_RENDER
    if (started.prepare_all && !replaying) {
        render::PipelineOptions po = render::pipeline_options();
        po.unseen = true;
        render::set_pipeline_options(po);
    }
#endif
#if TOAD_SETTINGS_APPLY
    const Fsr3Mode fsr3_mode = started.fsr3_mode;
    const bool fsr3_frames = started.fsr3_frame_generation;
#else
    const Fsr3Mode fsr3_mode = Fsr3Mode::off;
    const bool fsr3_frames = false;
#endif
    // FSR 3 as it was chosen at the start (its images are the renderer's), on the device in use.
    const auto use_fsr3 = [&display, fsr3_mode, fsr3_frames] { configure_fsr3(fsr3_mode, fsr3_frames, display.gpu().fsr3_storage_images); };
#if defined(_WIN32)
    constexpr bool kKeepBuffers = true;
#else
    constexpr bool kKeepBuffers = false;  // (not tried on a phone, a Mac or Linux yet)
#endif
    if (qilin::rt::env_switch("TOAD_KEEP_BUFFERS", kKeepBuffers))
        render::set_keep_buffers(reinterpret_cast<const void*>(uintptr_t{kAddressSpaceBase}),
                                 reinterpret_cast<const void*>(uintptr_t{kAddressSpaceBase + kAddressSpaceSize}));
    use_fsr3();
    render::attach(display, options.timing);
    on_decommit(&render::memory_leaving);
#if TOAD_GAME
    bool pause_for_menu = false;
    [[maybe_unused]] bool card_asked = false;  // the graphics card's time is wanted (CardTooSlow)
    bool pause_when_unfocused = false;
#if TOAD_SETTINGS_MENU && TOAD_GAME
    bool unfocused_said = false;  // the banner says that another window is in front
#endif
    bool pause_requested = false;
#endif
#if TOAD_AUDIO
    // The game's audio renderer (runtime/audio) into the family's output, stereo.
    // The output can be opened again on another device or with another latency (the settings menu) while the pump
    // pushes to it: under audio_lock, which the pump's push holds.
    static std::mutex audio_lock;
#if TOAD_GAME
    static bool audio_paused = false;
#endif
    // A run with no window (a replay's checks, a test) plays no sound on the computer's speakers: SDL's dummy
    // output, at the same pace. SDL_AUDIO_DRIVER in the environment still chooses (a hint doesn't override it).
    if (o.headless) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
#if TOAD_SETTINGS_APPLY
    static auto audio_out = std::make_unique<qilin::host::AudioOut>(started.sound_device, started.sound_latency_ms);
#else
    static auto audio_out = std::make_unique<qilin::host::AudioOut>();
#endif
    audio::hle::set_output([](const int16_t* pcm, size_t frames, int channels, unsigned rate) {
        // 5.1 chosen (the game then mixes FL FR FC LFE RL RR): played as 5.1, the output's stream opened with six
        // channels and SDL giving each speaker its own (a stereo device gets SDL's downmix). It used to be folded
        // to stereo here, so the setting never reached surround speakers. Mono is played on both sides.
        thread_local std::vector<int16_t> folded;
        const unsigned out_channels = channels == 6 ? 6u : 2u;
        if (channels == 1) {
            folded.resize(frames * 2);
            for (size_t k = 0; k < frames; k++) folded[k * 2] = folded[k * 2 + 1] = pcm[k];
            pcm = folded.data();
        }
        std::lock_guard lk(audio_lock);
        audio_out->push(pcm, frames, rate, out_channels);
        // Every 10 s of sound: how the device was kept fed (the latency it adds is target_ms + a device period).
        static uint64_t pushed = 0;
        pushed += frames;
        if (pushed >= 10u * rate) {
            pushed = 0;
            const qilin::host::AudioOut::Stats st = audio_out->take_stats();
            log("audio out: queued avg %.1f ms max %.1f ms (target %.1f ms, device period %.1f ms), speed %.4f, "
                "ran dry %u, dropped %u (%.1f ms), outage %.1f ms",
                st.average_ms, st.max_ms, audio_out->target_ms(), audio_out->device_period_ms(), st.ratio,
                unsigned(st.empty), unsigned(st.dropped), st.dropped_ms, st.outage_ms);
        }
    });
    // After a hold-up too long to make up, the pump refills the output's queue at once, its target's worth. (Set
    // here, once: the output callback runs under the pump's lock.)
    audio::hle::set_lead(std::chrono::milliseconds(static_cast<long long>(audio_out->target_ms())));
#if TOAD_REPLAY
    // A replay's sound follows its frames (60 a second of guest time), not the host's clock.
    // With its guest threads taking turns (guest_sched.h), the pump sleeps on the guest's clock instead.
    if (replay::active() && sched::on()) audio::hle::set_guest_timed(true);
    else if (replay::active()) audio::hle::set_pace([] { return double(replay::frame()) / 60.0; });
#endif
#endif
#if TOAD_SETTINGS_APPLY
    settings::Hooks hooks;
    hooks.operation_mode = [](bool on) { set_handheld(on); };
    hooks.vr_mode = [](bool allowed) { set_vr_allowed(allowed); };
    hooks.language = [](const std::string& code) { set_language(code); };
#if TOAD_AUDIO
    static unsigned volume_percent = 100;
    static bool volume_muted = false;
    hooks.volume = [](unsigned percent, bool muted) {
        // (Without audio_lock, which the pump's push holds while a device opens, half a second and more for a
        // Bluetooth headset: only this thread, the main one, swaps the output.)
        volume_percent = percent, volume_muted = muted;
        audio_out->set_volume(percent, muted);
    };
    static qilin::host::AudioShape sound_shape;
    hooks.sound_shape = [](bool mono, int balance, bool night) {
        sound_shape = {mono, night, balance};
        audio_out->set_shape(sound_shape);
    };
    hooks.sound_output = [](const std::string& device, unsigned latency_ms) {
        // Opened first, then swapped: the pump waits only for the swap.
        auto next = std::make_unique<qilin::host::AudioOut>(device, latency_ms);
        std::unique_ptr<qilin::host::AudioOut> old;
        {
            std::lock_guard lk(audio_lock);
            next->set_volume(volume_percent, volume_muted);
            next->set_shape(sound_shape);
            next->set_speed(pacing::followed_speed());
#if TOAD_GAME
            next->set_paused(audio_paused);
#endif
            old = std::exchange(audio_out, std::move(next));
        }
        // The new queue's worth from here on (outside audio_lock: the pump takes its own lock first, then that one).
        audio::hle::set_lead(std::chrono::milliseconds(static_cast<long long>(audio_out->target_ms())));
        log("audio out: now %s, %u ms ahead", device.empty() ? "the system's default device" : device.c_str(),
            latency_ms);
    };
#endif
    // The refresh the frame caps were last given, with the settings that went with it: the main loop gives pacing the
    // display's refresh again when it changes (the window dragged to another monitor, F11 to a full screen at another
    // rate, the menu's Display moving it), which only a change of settings did before.
    static std::mutex paced_lock;
    static qilin::host::DisplayRefresh paced_refresh;
    static bool paced_vsync = true, paced_vrr = false, paced = false, paced_follow = false;
    // What pacing goes by: the system's word for the display's rate, or, followed at 60 too (the player's choice), the
    // measured one, and then the sound's speed with it. paced_lock held.
    static const auto follow_display = [&display](bool set) {
        const auto refresh = paced_follow ? display.measured_refresh() : display.refresh_fraction();
        if (!set && refresh == paced_refresh) return false;
        paced_refresh = refresh;
        pacing::set_follow_display(paced_follow);
        pacing::set_display({refresh.num, refresh.den}, paced_vsync, paced_vrr);
#if TOAD_AUDIO
        static double sound_speed = 1.0;
        if (const double speed = pacing::followed_speed(); speed != sound_speed) {
            sound_speed = speed;
            audio::hle::set_speed(speed);
            log("host: the game goes at %.3f pictures a second, as the display does (%.3f Hz)", speed * 60, refresh.hz());
        }
        audio_out->set_speed(sound_speed);
#endif
        return true;
    };
    hooks.host = [&](const settings::Settings& edited) {
        settings::Settings s = edited;
#if TOAD_GAME
        pause_when_unfocused = s.pause_unfocused;
#endif
        qilin::rt::put_game_first(s.game_first);
        display.set_mouse_delta_middle_only(s.mouse_camera && s.mouse_camera_hold_middle);
        display.set_stick_response(s.stick_curve, s.swap_sticks);
        if (fsr3_config().enabled()) {
            s.fsr = false;
            s.anti_aliasing = settings::AntiAliasing::off;
        }
#if TOAD_SETTINGS_MENU
        settings::apply_to_display(display, s);
#else
        display.set_picture(settings::picture_of(s));
        if (display.fullscreen() != s.fullscreen) display.set_fullscreen(s.fullscreen);
        display.set_player_controllers(s.controller1, s.controller2);
        display.set_input_thresholds(s.stick_threshold, s.trigger_threshold, s.stick_deadzone, s.circular_sticks);
        display.set_rumble_strength(s.rumble_strength);
#endif
        // The display's refresh for the frame caps' grid, and how far ahead the game may run of it.
        {
            std::lock_guard lk(paced_lock);
            paced_vsync = s.vsync, paced_vrr = s.variable_refresh, paced_follow = s.follow_display, paced = true;
            follow_display(true);
        }
        render::set_frames_ahead(pacing::frames_ahead(s.vsync, s.low_latency));
        render::set_present_at_flip(!s.vsync || s.variable_refresh);  // (FIFO vsync paces the frames itself)
        render::set_anisotropy(float(s.anisotropic_filtering ? s.anisotropic_filtering : 1));
        render::set_read_in_place(s.read_in_place);
        render::set_one_step(s.one_step);
#if TOAD_POST && TOAD_RENDER
        {
            std::lock_guard lk(post_lock);
            post_options = {post::AntiAliasing(s.anti_aliasing), s.anisotropic_filtering, s.area_downscale};
        }
#endif
    };
    settings::set_hooks(std::move(hooks));
    settings::set_largest_image(display.gpu().properties.limits.maxImageDimension2D);
    const auto window_size = [&display](unsigned& w, unsigned& h) {
        int iw = 0, ih = 0;
        auto* window = static_cast<SDL_Window*>(display.sdl_window());
        if (!window) return false;
        // Full screen, the monitor's own mode (the window may still be at its windowed size while it changes over;
        // a 21:9 preset then takes the monitor's exact shape from the first frame, settings.cpp).
        if (display.fullscreen())
            if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
                m && m->w > 0 && m->h > 0) {
                const float density = m->pixel_density > 0.0f ? m->pixel_density : 1.0f;
                w = unsigned(std::lround(float(m->w) * density)), h = unsigned(std::lround(float(m->h) * density));
                return true;
            }
        if (!SDL_GetWindowSizeInPixels(window, &iw, &ih) || iw <= 0 || ih <= 0) return false;
        w = unsigned(iw), h = unsigned(ih);
        return true;
    };
    unsigned window_w = 0, window_h = 0;
    if (window_size(window_w, window_h)) {
        settings::set_window(window_w, window_h);
        log("host: the picture's area %ux%u (aspect %.4f)%s", window_w, window_h, double(window_w) / double(window_h),
            display.fullscreen() ? ", full screen" : "");
    }
    bool focused = display.focused();
    settings::apply_settings(started, settings::Apply::startup);  // before the game boots
    // (apply's focus starts as focused: a window that starts without it, the player clicking elsewhere during the
    // start, was never muted by mute_unfocused until it had gained and lost the focus once.)
    settings::set_focused(focused);
#endif
#if TOAD_SETTINGS_MENU
    std::unique_ptr<settings::Menu> menu;
    std::chrono::steady_clock::time_point next_menu_present{};
    std::chrono::steady_clock::time_point last_game_present{};
    uint64_t last_game_picture = 0;
    if (!o.headless && !replaying) {
        settings::Menu::Game game_controls{};
#if TOAD_GAME
        game_controls.pause = [&pause_for_menu](bool pause) { pause_for_menu = pause; };
        game_controls.parked = game::frames_parked;
#endif
#if TOAD_SAVE
        game_controls.backup_save = [] { return fs_backup_save(5000); };
        game_controls.add_player = [](bool copy, std::string& error) { return fs_add_player(5000, copy, error); };
        game_controls.player = fs_player();
#endif
        game_controls.mods = [] {
            std::vector<settings::Menu::Mod> mods;
            for (auto& mod : fs_mods()) mods.push_back({std::move(mod.name), mod.files, mod.replacing, mod.code, std::move(mod.shares)});
            return mods;
        };
#if TOAD_RENDER
        game_controls.forget_pipelines = render::forget_pipelines;
#endif
        game_controls.frame_cost = [&card_asked](bool wanted) {
            const auto cost = render::frame_cost(wanted || card_asked || settings::applied_adaptive_resolution());
            return std::pair{cost.gpu_ms, cost.record_ms};
        };
        game_controls.can_start_again = qilin::host::can_start_again();
        menu = std::make_unique<settings::Menu>(display, base, overrides, qilin::native_path(options.data),
                                                std::move(game_controls), writable);
        // One banner (each notify replaces the last): every mistake said, not only the last one.
        std::string said;
        for (const std::string& e : errors) said += (said.empty() ? "" : "\n") + e;
        for (const settings::Problem& p : problems) said += (said.empty() ? "" : "\n") + p.said();
#if !defined(_WIN32)
        if (const std::string stop = last_stop(); !stop.empty())
            said += (said.empty() ? "" : "\n") + settings::filled("The last game stopped: {0}\nIts log is captaintoad.log.prev in the data folder.", stop);
#endif
        if (trouble && !replaying)
            said += (said.empty() ? "" : "\n") +
                    (trouble.refused
                         ? settings::filled("The game can't write to its data folder, so nothing you play now will be saved ({0}): {1}", trouble.why, options.data)
                         : settings::filled("The disk with your saves is almost full ({0} MB left). Make some room, or the game may not be able to save.",
                                            std::to_string(trouble.left >> 20)));
        if (!said.empty()) menu->warn(said);
        else if (first_start) menu->show_hint();
        else if (settings::applied().muted) menu->notify(settings::tr("The sound is off."), 4000);
    }
#endif
    start_times.done("sound, picture and menu");
#if TOAD_HID
    static DisplayPads pads;
    hid::PadSource* source = &pads;
#if TOAD_REPLAY
    if (replaying) {  // the script's controllers, and nothing of the host's mapped on top
        source = replay::pad_source();
        hid::Config config = hid::config();
        config.stick_pointer = false, config.mouse_gyro = false;
        hid::set_config(config);
#if TOAD_GAME
        replay::set_mouse_sink(&game::add_mouse_motion);
        replay::set_control_sink([](std::string_view name, bool held) {
            if (name == "hide_hud") game::hide_hud(held);
            if (name == "fast_forward") game::set_fast_forward(held);
        });
#endif
    }
#endif
    hid::set_pad_source(source);
    RemapFn remap;
    HeldFn program_controls;
    [[maybe_unused]] bool open_menu = false;  // (the settings control was pressed)
    [[maybe_unused]] uint32_t pressed_controls = 0;  // the program's controls gone down at this pass
#if TOAD_SETTINGS_APPLY
    // The first player's controls as the settings bind them: the keyboard and the controller.
    static settings::Remapper remapper;
    const auto look_up = [&display, &overrides] {
        const settings::Settings s = settings::applied();
        remapper.look_up(s.controls,
                         [](const char* name, void* d) { return static_cast<qilin::host::Display*>(d)->key_code(name); },
                         &display);
        // A key's name the keyboard doesn't know (key:Spacebar written by hand for key:Space) binds nothing: said,
        // once a look-up, instead of a button that silently never works from the keyboard.
        for (const auto& list : s.controls)
            for (const settings::Binding& b : list)
                if (b.kind == settings::Binding::kKey && display.key_code(b.key.c_str()) < 0)
                    log("settings: key:%s isn't a recognized keyboard input (%s)", b.key.c_str(),
                        overrides.bindings ? "this run's bindings file" : "captaintoad.ini");
    };
    look_up();
    remap = [](const qilin::host::PadState& pad, const bool* keys, int key_count) {
        const settings::StickReading now = settings::applied_sticks();
        return remapper.apply(pad, keys, key_count, now.circular, now.press);
    };
    // The program's own controls: the menu, a screenshot, fast forward while it is held.
    program_controls = [&display, was = uint32_t{0}, on = uint32_t{0}, &open_menu, &pressed_controls](const qilin::host::PadState* pad, const bool* keys,
                                                                 int key_count) mutable {
        const uint32_t now = pad ? remapper.active_controls(*pad, keys, key_count) : 0;
        const uint32_t fresh = now & ~std::exchange(was, now);
        if (fresh & (1u << settings::kCtlScreenshot)) display.request_screenshot();
        if (fresh & (1u << settings::kCtlSettings)) open_menu = true;
        pressed_controls = fresh;
#if TOAD_GAME
        constexpr uint32_t held = 1u << settings::kCtlFastForward | 1u << settings::kCtlHideHud;
        // (Switched: they stay as they are while the menu is open or the window in the background, where nothing is read.)
        on = settings::applied_switch_held() ? on ^ (fresh & held) : now & held;
        game::set_fast_forward((on & (1u << settings::kCtlFastForward)) != 0);
        game::hide_hud((on & (1u << settings::kCtlHideHud)) != 0);
#else
        (void)on;
#endif
    };
#endif
#endif
#if TOAD_REPLAY
    replay::attach_display();
#endif
#if TOAD_SAVE
    // Before the game mounts its save: a staged import put in place, or on the first start, a save brought in from
    // an emulator if the player wants it (a message box; without a window, TOAD_IMPORT_SAVE says).
    if (!replaying) {
        save::Chooser choose = save::choose_from_environment;
#if TOAD_SAVE_ASK
        if (!o.headless) {
            std::function<std::string(const char*)> translate;
#if TOAD_SETTINGS_MENU
            translate = settings::tr;
#endif
            choose = [ask = save::message_box_chooser(translate)](const std::vector<save::Found>& found) {
                const auto pick = save::choose_from_environment(found);
                return pick == save::kNotAsked ? ask(found) : pick;
            };
        }
#endif
        const auto saves = save::player_folder(qilin::native_path(options.data), fs_player());
        if (fs_player() != 1) log("save: player %d's (%s)", fs_player(), qilin::utf8_path(saves).c_str());
        if (const save::Result kept = save::keep_start_backup(saves); !kept.message.empty())
            log("save: %s", kept.message.c_str());
        const save::Result r = save::at_startup(saves, save::Environment::current(), choose);
        if (!r.message.empty()) log("save: %s", r.message.c_str());
    }
#endif
    start_times.done("saves");
    nvn::preload_shaders();
    start_times.done("the shader pack");
#if TOAD_SETTINGS_APPLY
    // The window may have grown since (F11 while the shaders loaded): the game's pictures are planned for it as it is.
    SDL_PumpEvents();
    if (unsigned w = 0, h = 0; window_size(w, h) && (w != window_w || h != window_h)) settings::set_window(window_w = w, window_h = h);
#endif
    if (options.start) options.start();
    bool first_picture = false;
    const auto memory_line = [] {
        const auto used = plat::memory_used();
        return qilin::fill("{0} MB of memory in use, {1} at most", std::to_string(used.resident >> 20), std::to_string(used.most >> 20));
    };
    struct Said {
        const char* text;  // with {0} and {1}
        std::string first, second;
    };
    std::future<Said> screenshot_job;
    // In the log in English, on the screen in the player's language.
    const auto report_screenshot = [&](const Said& said) {
        log("%s", qilin::fill(said.text, said.first, said.second).c_str());
#if TOAD_SETTINGS_MENU
        if (menu && menu->ok()) menu->notify(settings::filled(said.text, said.first, said.second), 5000);
#endif
    };
    const auto finish_screenshot = [&] {
        try {
            report_screenshot(screenshot_job.get());
        } catch (const std::exception& error) {
            report_screenshot({"Could not save the screenshot: {0}", error.what(), {}});
        }
    };
#if TOAD_HID
    ButtonFilter shown_buttons;
#if TOAD_SETTINGS_MENU
    if (menu && menu->ok()) shown_buttons = [&menu](uint32_t id, uint32_t buttons) { return menu->game_pad_buttons(id, buttons); };
#endif
#endif
    std::optional<qilin::host::DeviceLost> lost_while_held;  // the graphics device lost during the step below
    bool card_away = false;  // draw_again waits for a card: there is nothing to draw with
    if (!o.headless && !replaying) {
        // The game goes on while its window is moved or resized (Windows keeps the poll below for as long).
        display.set_live_resize([&] {
            // (Called from inside the system's own window handling, which nothing may be thrown through.)
            if (lost_while_held || card_away) return;
#if TOAD_HID
            // Nothing reads the controls meanwhile: what was held when the window was taken stayed held, and Toad ran on.
            pads.let_go();
#endif
            qilin::host::throw_lost(true);
            try {
                render::pump_wait(1000);
#if TOAD_SETTINGS_MENU
                if (menu && menu->is_open()) display.present_again();
#endif
            } catch (const qilin::host::DeviceLost& lost) {
                lost_while_held = lost;
            } catch (const std::bad_alloc&) {
                lost_while_held = kNoMemory;
            }
            qilin::host::throw_lost(false);
        });
    }
    // Ctrl+C, the console's window closed, the session ending: as the window's close.
    qilin::host::take_quit_requests(!o.headless);
    if (!o.headless) qilin::host::watch_session_end();  // (after the window: SDL has set the program's DPI awareness)
    bool end_soon = false;
    // Sent to the background (iPadOS, Android), the app may be ended there without another word: the pipelines made since
    // the cache's last save (up to 20 s of them) and the log's last lines are written as it goes. The system ends the
    // largest apps first: what the game no longer needs is given back.
    const auto give_back = [] {
#if TOAD_RENDER
        render::release_unused();
#endif
#if defined(__ANDROID__)
        mallopt(M_PURGE, 0);  // (what the program itself has freed, which its allocator keeps for later)
#endif
    };
    display.set_background_step([&lost_while_held, give_back] {
#if TOAD_RENDER
        render::save_pipelines();
#endif
        try {
            give_back();
        } catch (const qilin::host::DeviceLost& lost) {
            lost_while_held = lost;
        }
        qilin::host::settle_writes();  // (a save under way)
        flush_log();
    });
#if (defined(__ANDROID__) || defined(QILIN_IOS)) && TOAD_SETTINGS_APPLY
    std::chrono::steady_clock::time_point next_heat_look{};
    bool hot = false, saving = false;
#endif
#if TOAD_GAME
    qilin::host::PictureWatch picture_watch;
    // TOAD_SLOW_FRAMES=<ms>: what the game's threads are at, once for each picture that takes longer.
    const std::chrono::milliseconds slow_frame(qilin::rt::env_integer<uint32_t>("TOAD_SLOW_FRAMES").value_or(0));
    auto slow_since = std::chrono::steady_clock::now();
    uint64_t slow_picture = 0;
    bool slow_told = false;
#endif
    // The graphics device lost while the game runs (the driver stopped or reset the GPU: a driver's fault or its update,
    // a card overheating, the computer woken from sleep), or a picture that couldn't be finished for another reason: no
    // memory, the GPU not done after half a minute, the window's surface gone. The call that found out threw host::DeviceLost, which ended
    // the loop's pass. Here everything that draws is made again on a new device, and the game goes on where it was: its
    // textures come from its own memory again; a picture it had drawn once to keep is black until it draws it anew. Lost
    // three times in two minutes, or no device to be had: the program ends with the reason, as it did at the first.
    std::vector<std::chrono::steady_clock::time_point> losses;
    // While no card is there (the driver being updated) the window waits for one, and can be closed: false then.
    const auto draw_again = [&](const qilin::host::DeviceLost& lost) {
        qilin::host::throw_lost(false);  // (one more while this one is cleared ends the program)
        // (A driver that hangs may never come back from what follows: then the program ends with the reason too.)
        std::optional<LongestWait> longest(std::in_place, 90, qilin::host::describe(lost));
        const auto began = std::chrono::steady_clock::now();
        std::erase_if(losses, [began](auto t) { return began - t > std::chrono::minutes(2); });
        losses.push_back(began);
        const bool stopped = lost.result == VK_ERROR_DEVICE_LOST;
        bool waiting_told = false;
        if (stopped) log("host: %s: the graphics driver stopped or reset the GPU (%zu in the last two minutes)", lost.call, losses.size());
        else log("host: %s: the picture is begun anew (%zu in the last two minutes)", qilin::host::describe(lost).c_str(), losses.size());
        if (losses.size() >= 3) qilin::host::die_of(lost);
        flush_log();
#if TOAD_GAME
        game::pause_frames(true);
#endif
#if TOAD_SETTINGS_MENU
        if (menu) menu->device_lost();
#endif
        display.rumble(false);
        render::detach(true);  // (and lets go of the game's threads that wait for a picture or the GPU)
#if TOAD_POST
        post_passes.reset();
#endif
#if TOAD_GAME
        // The game stands at the start of its next frame meanwhile (a loading screen may take longer: it goes on, and
        // its work waits in the queue).
        for (int k = 0; k < 200 && !game::frames_parked(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
#if TOAD_AUDIO && TOAD_GAME
        const bool silence = !audio_paused;
        if (silence) {
            audio::hle::set_paused(true);
            const std::lock_guard lk(audio_lock);
            audio_out->set_paused(true);
        }
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(losses.size() * 500));  // (a driver starting again needs a moment)
        if (stopped) {
            longest.reset();  // (a wait the player sees and can end)
            card_away = true;
            const auto waited = display.wait_for_card([&](unsigned none_yet) {
                if (none_yet == 1 && !std::exchange(waiting_told, true)) log("host: no graphics card can be drawn with just now: the game waits until one can"), flush_log();
                return !qilin::host::quit_requested(&end_soon);
            });
            card_away = false;
            if (waited == qilin::host::Display::CardWait::Closed) {
                log("host: closed, or asked to end, while waiting for the graphics driver");
                return false;
            }
            if (waited == qilin::host::Display::CardWait::None) log("host: no graphics card in 90 seconds");
            longest.emplace(90, qilin::host::describe(lost));
        }
        display.renew_device();
#if TOAD_POST
        post_passes = std::make_unique<post::Post>(display.gpu());
#endif
        use_fsr3();
        render::attach(display, options.timing);
#if TOAD_SETTINGS_MENU
        if (menu) {
            menu->device_renewed();
            if (menu->ok())
                menu->warn(stopped ? settings::tr("The graphics driver stopped and was started again. The game goes on where it was.")
                           : qilin::host::out_of_memory(lost.result)
                               ? settings::tr("The memory ran out and the picture was started again. A lower internal resolution needs less.")
                               : settings::tr("The picture was started again. The game goes on where it was."),
                           8000);
        }
#endif
#if TOAD_AUDIO && TOAD_GAME
        if (silence) {
            {
                const std::lock_guard lk(audio_lock);
                audio_out->set_paused(false);
            }
            audio::hle::set_paused(false);
        }
#endif
#if TOAD_GAME
        game::pause_frames(pause_requested);
#endif
        log("host: drawing again on %s after the lost device, %.1f s later", display.gpu().name.c_str(),
            std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
        return true;
    };
    // (Tests.) TOAD_TEST_DEVICE_LOST=<pictures>: once that many were shown, the driver answers as if the device were lost.
    auto lose_at = qilin::rt::env_integer<uint64_t>("TOAD_TEST_DEVICE_LOST");
#if TOAD_GAME && TOAD_SETTINGS_APPLY && TOAD_RENDER
    game::SceneShare scene_share;
    uint64_t shared_picture = 0;
    game::CardTooSlow slow_card;
    auto last_picture = std::chrono::steady_clock::now();
    // The card it was told of last: once for each, or a player who likes it so would hear it at every start.
    const std::filesystem::path slow_card_told = qilin::native_path(options.data) / "slow-card.txt";
    std::string slow_card_known;
    if (!o.headless && !replaying) (void)qilin::rt::read_file(slow_card_told, slow_card_known, 4096);
#endif
    qilin::rt::raise_game_thread();  // (the thread that hands the GPU its work)
    while (display.poll()) {
        try {
        if (const auto lost = std::exchange(lost_while_held, std::nullopt)) throw *lost;
        qilin::host::throw_lost(true);
        if (display.take_low_memory()) give_back();
        if (lose_at && render::presented() >= *lose_at) {
            lose_at.reset();
            qilin::host::lose_next_submit();
        }
        if (qilin::host::quit_requested(&end_soon)) {
            log("host: the system asks the game to end");
            break;
        }
        if (render::presented()) {
            qilin::host::start_shows(std::chrono::steady_clock::now());
            if (!std::exchange(first_picture, true))
                log("start: the first picture after %s; %s", start_times.line("the game itself").c_str(), memory_line().c_str());
        }
#if TOAD_SAVE && TOAD_SETTINGS_MENU
        if (menu && menu->ok()) switch (save::take_trouble()) {
        case save::Trouble::none: break;
        case save::Trouble::not_saved:
            menu->warn(settings::tr("The game couldn't save! What you did since the last save is lost when you quit. The log says why."), 20000, settings::Menu::About::saving);
            break;
        case save::Trouble::disk_full:
            menu->warn(settings::tr("The game couldn't save: the disk is full! Make room, then go on playing so that it saves again."), 20000, settings::Menu::About::saving);
            break;
        case save::Trouble::restored:
            menu->warn(settings::tr("Your save was damaged. The newest backup has taken its place; the damaged one is kept."));
            break;
        case save::Trouble::not_restored:
            menu->warn(settings::tr("Your save is damaged, and its backup couldn't be put in its place. Quit and start the game again: the backup is kept."), 20000, settings::Menu::About::saving);
            break;
        case save::Trouble::not_imported:
            menu->warn(settings::tr("The save you chose couldn't be brought in. Choose it again under Import save in the settings."));
            break;
        }
#endif
        bool menu_open = false;
#if TOAD_SETTINGS_MENU
        if (menu && menu->ok()) {
            menu->tick();
            if (menu->quit_requested()) break;
            menu_open = menu->blocks_game_input();
#if TOAD_HID && TOAD_SETTINGS_APPLY
            if (menu->take_controls_changed()) look_up();
#endif
        }
#endif
#if TOAD_SETTINGS_APPLY
        if (unsigned w = 0, h = 0; window_size(w, h) && (w != window_w || h != window_h))
            settings::set_window(window_w = w, window_h = h);
        if (const bool f = display.focused(); f != focused) settings::set_focused(focused = f);
#if defined(__ANDROID__) || defined(QILIN_IOS)
        // A hot phone or iPad: the pictures between the game's steps go first, before the system slows the game itself.
        if (const auto now = std::chrono::steady_clock::now(); now >= next_heat_look) {
            next_heat_look = now + std::chrono::seconds(5);
            if (const bool h = qilin::host::hot_after(hot, qilin::host::thermal_status()); h != hot) {
                hot = h;
                log("host: the device %s", h ? "is hot: 60 pictures a second at most until it has cooled" : "has cooled");
            }
            // The same for a player who has told the phone or the iPad to save its battery.
            if (const bool s = qilin::host::power_saving(); s != saving) {
                saving = s;
                log("host: the device %s", s ? "saves its battery: 60 pictures a second at most meanwhile" : "no longer saves its battery");
            }
            settings::set_hot(hot || saving);
        }
#endif
#if TOAD_GAME
        if (const int rate = game::settings().frame_rate; rate > 0) display.set_picture_rate(rate > 240 ? 0 : rate);
#endif
        {
            std::lock_guard lk(paced_lock);
            if (paced && follow_display(false)) {
                if (const auto& refresh = paced_refresh; refresh.num) log("host: the display's refresh is now %.2f Hz", refresh.hz());
                else log("host: the display's refresh is no longer available");
            }
        }
#endif
        bool input_blocked = menu_open || display.focus_interrupted() || !display.focused();
        uint32_t work_wait_us = 1000;
#if TOAD_HID
#if TOAD_GAME
        if (hid::assisted()) nx::game::note_pointer_activity();  // (player two's cursor is there all the time)
#endif
        if (!replaying) input_blocked = pads.sample(display, remap, input_blocked, shown_buttons, program_controls);
#if TOAD_SETTINGS_MENU
        if (std::exchange(open_menu, false) && menu) menu->open();
#if TOAD_SETTINGS_APPLY
        if (const uint32_t fresh = std::exchange(pressed_controls, 0); fresh && menu) {
            if (fresh & (1u << settings::kCtlVolumeDown)) menu->change_volume(-10);
            if (fresh & (1u << settings::kCtlVolumeUp)) menu->change_volume(10);
            if (fresh & (1u << settings::kCtlMute)) menu->toggle_mute();
        }
#endif
#endif
#endif
#if TOAD_GAME
        // (Not before the first picture: it would stand on a black screen, with nothing to say why.)
        const bool unfocused = pause_when_unfocused && !display.focused() && render::presented() != 0;
#if TOAD_SETTINGS_MENU
        if (unfocused != std::exchange(unfocused_said, unfocused) && menu && menu->ok()) {  // (said on the picture)
#if defined(__ANDROID__)
            menu->pause_note(unfocused ? settings::tr("Paused: another app is in front. Touch the picture to go on.") : "");
#else
            menu->pause_note(unfocused ? settings::tr("Paused: another window is in front.") : "");
#endif
        }
#endif
        const bool should_pause = !replaying && !o.headless &&
                                  (pause_for_menu || display.in_background() || unfocused);
        if (should_pause != pause_requested) {
            pause_requested = should_pause;
            game::pause_frames(should_pause);
        }
        const bool parked = should_pause && game::frames_parked();
        int64_t to_menu_picture = 0;
#if TOAD_SETTINGS_MENU
        to_menu_picture = std::chrono::duration_cast<std::chrono::nanoseconds>(next_menu_present - std::chrono::steady_clock::now()).count();
#endif
        work_wait_us = pacing::main_wait_us(parked, display.in_background(), menu_open, to_menu_picture);
        pacing::rest(parked || (should_pause && display.in_background()));
        display.set_attended(menu_open, parked);
        // (Not a run without a window, or a replay: nobody is at them.)
        qilin::rt::rest_game_threads(!replaying && !o.headless && (parked || display.in_background() || !display.focused()));
#if TOAD_AUDIO
        // (In the background at once: a loading screen plays on until the game's next frame.)
        if (const bool quiet = parked || display.in_background(); quiet != audio_paused) {
            if (quiet) audio::hle::set_paused(true);
            {
                const std::lock_guard lk(audio_lock);
                audio_paused = quiet;
                audio_out->set_paused(quiet);
            }
            if (!quiet) audio::hle::set_paused(false);
        }
#endif
        if (!replaying && !input_blocked) {
            float dx = 0, dy = 0;
            if (display.take_mouse_delta(dx, dy)) game::add_mouse_motion(dx, dy);
        } else if (!replaying) {  // (a script's own is added by its frames)
            game::clear_mouse_motion();
        }
#endif
        (void)input_blocked;
        (void)menu_open;
#if TOAD_SETTINGS_MENU
        if (menu && menu->ok() && !replaying)
            if (const auto notice = player_notices().take())
                menu->warn(settings::filled(notice->text, notice->value), 8000,
                           notice->text == std::string_view("The game was saved this time.") ? settings::Menu::About::saving : settings::Menu::About::itself);
#endif
        if (screenshot_job.valid() && screenshot_job.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
            finish_screenshot();
        if (display.take_screenshot_request() && !replaying) {
            if (screenshot_job.valid()) {
                report_screenshot({"A screenshot is still being saved.", {}, {}});
            } else if (auto shot = render::screenshot(); shot.rgba.empty()) {
                report_screenshot({"The game image could not be captured.", {}, {}});
            } else {
                try {
                    const auto folder = options.screenshot_directory.empty()
                        ? qilin::native_path(options.data) / "screenshots" : options.screenshot_directory;
                    screenshot_job = std::async(std::launch::async, [folder, taken = std::move(shot)]() mutable -> Said {
                        const auto file = folder / (qilin::host::capture_archive_name() + ".png");
                        std::error_code error;
                        std::filesystem::create_directories(folder, error);
                        // Compressed (the captures' own writer stores the pixels: 25 MB for a 4K screenshot), opaque.
                        for (size_t k = 3; k < taken.rgba.size(); k += 4) taken.rgba[k] = 0xFF;
                        std::string why = error ? error.message() : std::string{};
                        const bool saved = !error && qilin::host::save_png(file, taken.width, taken.height, std::span<const uint8_t>(taken.rgba), why);
                        if (saved) return {"Screenshot saved to {0}", qilin::utf8_path(file), {}};
                        return {"Could not save the screenshot to {0}: {1}", qilin::utf8_path(folder), why.empty() ? "?" : why};
                    });
                } catch (const std::exception& error) {
                    report_screenshot({"Could not save the screenshot: {0}", error.what(), {}});
                }
            }
        }
        render::pump_wait(work_wait_us);
#if TOAD_GAME
        if (parked) {
            display.break_frame_interval();
            render::break_timing_interval();
        }
        if (slow_frame.count()) {
            const auto now = std::chrono::steady_clock::now();
            if (const uint64_t pictures = render::presented(); pictures != std::exchange(slow_picture, pictures)) {
                slow_since = now, slow_told = false;
            } else if (pictures && !slow_told && now - slow_since > slow_frame) {
                slow_told = true;
                sched::report_threads(qilin::fill("slow frame after picture {0}: the game's threads, and what each called last",
                                                  std::to_string(pictures)).c_str());
            }
        }
        if (const std::string line = qilin::rt::look_at_frames(render::presented(), parked || menu_open || display.in_background());
            !line.empty())
            log("%s", line.c_str());
        // (Not before its first picture: the start takes as long as it takes.)
        if (const uint64_t pictures = render::presented(); pictures && !o.headless)
            if (const std::string line = picture_watch.look(std::chrono::steady_clock::now(), pictures,
                                                            parked || menu_open || display.in_background());
                !line.empty()) {
                log("host: %s", line.c_str());
                if (picture_watch.told()) sched::report_threads("the game's threads, and what each called last");
            }
#endif
#if TOAD_GAME && TOAD_SETTINGS_APPLY && TOAD_RENDER
        // adaptive_resolution: a look at the graphics card's time with each new picture.
        if (const uint64_t pictures = render::presented(); pictures != std::exchange(shared_picture, pictures)) {
            if (settings::applied_adaptive_resolution()) {
                const int fps = game::settings().frame_rate;
                const float was = scene_share.value();
                const float share = scene_share.update(render::frame_cost(true).gpu_ms, 1000.0 / (fps > 240 ? 60 : fps));
                if (share != was) log("host: the 3D scene at %.0f %% of its lines", double(share) * 100);
                game::set_scene_share(share);
            } else if (scene_share.value() < 1) {
                scene_share.reset();
                game::set_scene_share(1);
            }
#if TOAD_SETTINGS_MENU
            const auto now = std::chrono::steady_clock::now();
            const double since = std::chrono::duration<double, std::milli>(now - std::exchange(last_picture, now)).count();
            if (menu && menu->ok() && !o.headless && !replaying && slow_card_known != display.gpu().name) {
                const settings::Settings s = settings::applied();
                const int fps = game::settings().frame_rate;
                if (parked || menu_open || display.in_background() || game::settings().fast_forward || fps > 60 || s.adaptive_resolution ||
                    s.fsr3_mode != Fsr3Mode::off || (s.internal_scale && s.internal_scale < 100) ||
                    !game::option_works(game::Option::scene_size)) {
                    slow_card.pause();
                } else if (slow_card.look(since, card_asked ? render::frame_cost(true).gpu_ms : 0, 1000.0 / fps)) {
                    slow_card_known = display.gpu().name;
                    (void)qilin::rt::write_file_atomically(slow_card_told, slow_card_known);
                    log("host: %s needs longer for a picture than there is time: told the player of adaptive_resolution", slow_card_known.c_str());
                    menu->warn(settings::filled("The graphics card is too slow for this picture. In the settings, under {0}, \"{1}\" makes the game smoother.",
                                                settings::tr("Display"), settings::tr("Lower the resolution when the game is too slow")),
                               15000);
                }
                card_asked = slow_card.asks_card();
            }
#endif
        }
#endif
#if TOAD_SETTINGS_MENU
        // (And while the game waits for its files' drive: the banner that says so, over the last picture.)
        // (And while another window is in front: why the picture stands still.)
#if TOAD_GAME
        const bool note_only = unfocused_said && !display.in_background() && !(menu_open && menu && menu->is_open());
#else
        constexpr bool note_only = false;
#endif
        if (menu && ((menu_open && menu->is_open()) || fs_files_awaited() || note_only)) {
            const auto now = std::chrono::steady_clock::now();
            const uint64_t picture = render::presented();
            if (picture != last_game_picture) {
                last_game_picture = picture;
                last_game_present = now;
            }
#if TOAD_GAME
            const bool menu_parked = game::frames_parked();
#else
            constexpr bool menu_parked = false;
#endif
            if (now >= next_menu_present && (menu_parked || now - last_game_present >= std::chrono::milliseconds(100))) {
                next_menu_present = now + std::chrono::milliseconds(note_only ? 250 : 16);
                display.present_again();
            }
        }
#endif
#if TOAD_REPLAY
        const auto frame = render::last_present();
        replay::shown(frame.number, [&] { return frame.has_image ? display.read_back() : std::vector<uint8_t>{}; },
                      o.width, o.height);
        if (replay::finished()) break;
#endif
        } catch (const qilin::host::DeviceLost& lost) {
            if (!draw_again(lost)) break;
        } catch (const std::bad_alloc&) {
            if (!draw_again(kNoMemory)) break;
        }
        qilin::host::throw_lost(false);  // (only around what draws: elsewhere a lost device ends the program, with the reason)
    }
    qilin::host::throw_lost(false);  // (left by the loop's break)
    (void)replaying;
    log("host: the end (the window closed, the menu's quit or the replay's end)");
    display.set_live_resize(nullptr);
    display.set_background_step({});
    display.rumble(false);  // (the program ends without letting the controllers go: one could hum on)
    log("host: %s", memory_line().c_str());
    if (const std::string line = qilin::rt::long_frames_summary(); !line.empty()) log("%s", line.c_str());
    if (const auto kinds = plat::memory_kinds(kHeapBase, kHeapBase + kHeapMax); kinds.within)
        log("host: of it %llu MB the game's own memory, %llu MB programs and files, %llu MB this program's and the graphics driver's",
            static_cast<unsigned long long>(kinds.within >> 20), static_cast<unsigned long long>(kinds.files >> 20),
            static_cast<unsigned long long>(kinds.rest >> 20));
#if TOAD_SETTINGS_MENU
    // (A window closed at once may have been black: only the menu's own Quit says that the player saw it.)
    if (menu && menu->quit_requested()) qilin::host::start_done();
#endif
#if TOAD_SETTINGS_APPLY
    // The window as it is left, for the next start. (--window-size: this run's alone.)
    if (!o.headless && !replaying && writable && !(options.width && options.height)) {
        uint32_t w = base.window_width, h = base.window_height;
        if (display.window_geometry(base.window_x, base.window_y, w, h, base.window_maximized))
            base.window_width = w, base.window_height = h;
        if (base.window_width < 320 || base.window_height < 180 || base.window_width > 9999 || base.window_height > 9999)
            base.window_width = base.window_height = 0;
#if TOAD_SETTINGS_MENU
        if (!menu || !menu->ok())
#endif
            (void)settings::save_settings(qilin::native_path(options.data), base);
    }
#endif
#if TOAD_SETTINGS_MENU
    if (menu && menu->ok()) menu->finish();
#endif
    // Gone from the screen and quiet at once: what is still to be saved takes half a second or more (the graphics cache
    // alone some 0.4 s), in which the window stood there with its last picture and the sound went on.
    if (auto* window = static_cast<SDL_Window*>(display.sdl_window()); window && !o.headless) SDL_HideWindow(window);
#if TOAD_AUDIO
    audio_out->set_volume(0, true);
#endif
    if (screenshot_job.valid()) finish_screenshot();
#if TOAD_AUDIO
    audio::hle::finish_capture();
#endif
    // A save the game is committing is let finish first (it takes well under a second), not cut short and dropped.
    if (!fs_hold_for_exit(end_soon ? 2000 : 3000)) log("host: a file call of the game's was still going: leaving without it");
    // The renderer let go of the GPU first: it saves the pipeline cache and waits for its work. Then out, with the
    // game's threads still running: no destructors.
    render::detach();
    stub_report();
    flush_log();  // (the lines still waiting for the log's writer)
    qilin::host::quit_done();  // (signing out of Windows waits for this)
#if TOAD_SETTINGS_MENU
    if (menu && menu->start_again_requested() && !qilin::host::quit_requested() && !qilin::host::start_again())
        log("host: the game couldn't be started again"), flush_log();
#endif
#if TOAD_REPLAY
    std::_Exit(replay::capture_failed() ? 1 : 0);
#else
    std::_Exit(0);
#endif
}

}  // namespace nx

#if defined(__ANDROID__)
extern "C" JNIEXPORT void JNICALL Java_io_github_qilin1066_captaintoad_GameActivity_nativeSurface(JNIEnv*, jclass) {
    qilin::host::surface_replaced();
}
#endif
