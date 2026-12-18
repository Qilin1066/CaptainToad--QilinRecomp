// Replays and frame capture for the program (replay.hpp).
#include "nx/replay/replay.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>

#include "nx/replay/capture.hpp"
#include "nx/replay/clock.hpp"
#include "nx/replay/player.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/options.hpp"

namespace nx::replay {

void Clock::next_frame() {
    const uint64_t target = (frame_.fetch_add(1, std::memory_order_relaxed) + 1) * kTicksPerFrame;
    uint64_t now = ticks_.load(std::memory_order_relaxed);
    while (now < target && !ticks_.compare_exchange_weak(now, target, std::memory_order_relaxed)) {
    }
}

namespace {

void log_stderr(const char* line) { std::fprintf(stderr, "replay: %s\n", line); }

struct State {
    std::mutex lock;
    std::condition_variable cv;
    std::atomic<void (*)(const char*)> log{log_stderr};
    Settings settings;
    bool started = false;
    std::unique_ptr<Player> player;
    std::unique_ptr<Capture> capture;
    Clock clock;
    uint64_t frames = 0;     // presents (the guest's side)
    uint64_t shown = 0;      // presents the main thread has looked at
    uint64_t generation = 0;
    bool attached = false;   // the main thread calls shown()
    bool skipped_logged = false;
    bool end_logged = false;
};

State& state() {
    static State s;
    return s;
}

void say(const std::string& line) { state().log.load(std::memory_order_relaxed)(line.c_str()); }

bool want_pictures(const State& s) {
    return (s.capture && (s.capture->hashing() || !s.settings.shot_dir.empty())) || (s.player && s.player->wants_hashes());
}

std::optional<uint64_t> end_frame(const State& s) {
    std::optional<uint64_t> end;
    if (s.settings.end_frame) end = s.settings.end_frame;
    if (s.player) {
        const auto script_end = s.player->end_frame();
        if (script_end && (!end || *script_end < *end)) end = script_end;
    }
    return end;
}

void reset(State& s) {
    ++s.generation;
    s.settings = {};
    s.started = s.attached = s.skipped_logged = s.end_logged = false;
    s.player.reset();
    s.capture.reset();
    s.clock.reset();
    s.frames = s.shown = 0;
    s.cv.notify_all();
}

bool parse_capture_frames(const Settings& settings, Capture::Options& options, std::string& error) {
    if (!parse_frames(settings.hash_frames, options.hash_frames, error)) {
        error = "TOAD_HASH_FRAMES: " + error;
        return false;
    }
    if (!parse_frames(settings.shot_frames, options.shot_frames, error)) {
        error = "TOAD_SHOT_FRAMES: " + error;
        return false;
    }
    return true;
}

}  // namespace

bool settings_from(Getenv get, Settings& out, std::string& error) {
    out = {};
    auto value = [&](const char* name) -> std::string {
        const char* v = get(name);
        return v ? std::string(v) : std::string();
    };
    const std::string replay = value("TOAD_REPLAY");
    out.active = !replay.empty() && replay != "0";
    if (out.active && replay != "1") out.script = replay;
    if (const std::string frames = value("TOAD_REPLAY_FRAMES"); !frames.empty()) {
        if (!parse_time(frames, out.end_frame) || !out.end_frame) {
            error = "TOAD_REPLAY_FRAMES: not a frame count: " + frames;
            return false;
        }
    }
    out.hashes = value("TOAD_PICTURE_HASHES");
    out.hash_frames = value("TOAD_HASH_FRAMES");
    out.shot_dir = value("TOAD_SHOTS");
    out.shot_frames = value("TOAD_SHOT_FRAMES");
    const std::string headless = value("TOAD_HEADLESS");
    out.headless = qilin::rt::parse_switch(headless).value_or(!headless.empty()) || !out.hashes.empty() || !out.shot_dir.empty();
    Capture::Options check;
    return parse_capture_frames(out, check, error);
}

void set_log(void (*log)(const char*)) { state().log.store(log ? log : log_stderr, std::memory_order_relaxed); }

bool start(const Settings& settings, std::string& error) {
    Capture::Options options;
    if (!parse_capture_frames(settings, options, error)) return false;
    std::unique_ptr<Player> player;
    if (settings.active) {
        Script script;
        if (!settings.script.empty() && !load_script(qilin::native_path(settings.script), script, error)) {
            error = settings.script + ": " + error;
            return false;
        }
        player = std::make_unique<Player>(std::move(script), settings.by_position);
    }
    State& s = state();
    const std::lock_guard l(s.lock);
    reset(s);
    if (!settings.hashes.empty() || !settings.shot_dir.empty()) {
        options.hashes = settings.hashes;
        options.shot_dir = qilin::native_path(settings.shot_dir);
        auto capture = std::make_unique<Capture>(std::move(options), [](const std::string& line) { say(line); });
        if (!capture->ok()) {
            error = capture->error();
            return false;
        }
        s.capture = std::move(capture);
    }
    s.settings = settings;
    s.player = std::move(player);
    s.settings.headless |= s.capture != nullptr || (s.player && s.player->wants_hashes());
    s.started = true;
    return true;
}

bool start_from_env() {
    Settings settings;
    std::string error;
    if (!settings_from([](const char* name) -> const char* { return std::getenv(name); }, settings, error) || !start(settings, error)) {
        say(error);
        return false;
    }
    const State& s = state();
    if (s.settings.active)
        say("TOAD_REPLAY: fixed clocks (19.2 MHz from 0, 2026-01-01 UTC), input from " +
            (s.settings.script.empty() ? std::string("nobody") : s.settings.script));
    if (s.capture) say("pictures: hashes " + (s.settings.hashes.empty() ? std::string("off") : s.settings.hashes) +
                       ", PNGs " + (s.settings.shot_dir.empty() ? std::string("off") : s.settings.shot_dir));
    if (const auto end = end_frame(s)) say("the run ends at frame " + std::to_string(*end));
    return true;
}

void stop() {
    State& s = state();
    const std::lock_guard l(s.lock);
    reset(s);
}

bool active() { return state().settings.active; }
bool capturing() { return want_pictures(state()); }
bool headless() { return state().settings.headless; }
nx::hid::PadSource* pad_source() { return state().player.get(); }

uint64_t system_tick() { return state().clock.tick(); }
int64_t posix_seconds() { return state().clock.posix_seconds(); }
uint64_t clock_now() { return state().clock.peek(); }
void clock_advance_to(uint64_t tick) { state().clock.advance_to(tick); }

void on_present() {
    State& s = state();
    std::unique_lock l(s.lock);
    if (!s.started) return;
    const uint64_t f = ++s.frames;
    if (s.settings.active) s.clock.next_frame();
    if (s.player) s.player->on_present();
    if (!s.attached || !want_pictures(s)) return;
    // Lockstep: the game goes on once this frame's picture is taken, so each picture is the frame's own.
    const uint64_t generation = s.generation;
    for (int waited = 0; s.generation == generation && s.started && s.attached && s.shown < f; ) {
        if (s.cv.wait_for(l, std::chrono::seconds(10)) == std::cv_status::timeout)
            say("frame " + std::to_string(f) + ": waiting " + std::to_string(waited += 10) + " s for its picture");
    }
}

void mark(std::string_view name) {
    State& s = state();
    const std::lock_guard l(s.lock);
    if (s.player) s.player->mark(name);
}

uint64_t frame() {
    State& s = state();
    const std::lock_guard l(s.lock);
    return s.frames;
}

void attach_display() {
    State& s = state();
    const std::lock_guard l(s.lock);
    s.attached = true;
}

void shown(uint64_t presented, const std::function<std::vector<uint8_t>()>& read_back, uint32_t width, uint32_t height) {
    State& s = state();
    std::unique_lock l(s.lock);
    if (!s.started || presented <= s.shown) return;
    if (presented > s.shown + 1 && !s.skipped_logged && want_pictures(s)) {
        say("frames " + std::to_string(s.shown + 1) + " to " + std::to_string(presented - 1) +
            " shown without their pictures taken (attach_display: lockstep)");
        s.skipped_logged = true;
    }
    const std::vector<std::string> shots = s.player ? s.player->shots(presented) : std::vector<std::string>{};
    const bool wanted = (s.capture && s.capture->wants(presented, !shots.empty())) || (s.player && s.player->wants_hashes());
    if (wanted) {
        // (The guest waits for this frame in on_present, or has run on without lockstep: either way the lock isn't
        // needed for the read back.)
        const uint64_t generation = s.generation;
        l.unlock();
        const std::vector<uint8_t> rgba = read_back();
        l.lock();
        if (s.generation != generation || presented <= s.shown) return;
        const uint64_t pixels = uint64_t{width} * height;
        if (!width || !height || pixels > rgba.size() / 4) {
            say("frame " + std::to_string(presented) + ": no picture to read back");
        } else {
            const std::span<const uint8_t> picture(rgba.data(), static_cast<size_t>(pixels) * 4);
            const uint64_t hash = s.capture ? s.capture->picture(presented, width, height, picture, shots) : picture_hash(picture);
            if (s.player) s.player->picture_hash(presented, hash);
        }
    }
    s.shown = std::max(s.shown, presented);
    s.cv.notify_all();
}

bool finished() {
    State& s = state();
    const std::lock_guard l(s.lock);
    const auto end = end_frame(s);
    // The display can see a new frame before the guest reaches on_present().
    const uint64_t reached = s.attached ? std::min(s.shown, s.frames) : s.frames;
    if (!s.started || !end || reached < *end) return false;
    if (!s.end_logged) {
        s.end_logged = true;
        const size_t waiting = s.player ? s.player->waiting() : 0;
        say("frame " + std::to_string(reached) + ": the end" +
            (waiting ? " (" + std::to_string(waiting) + " script lines never started)" : std::string()));
    }
    return true;
}

}  // namespace nx::replay
