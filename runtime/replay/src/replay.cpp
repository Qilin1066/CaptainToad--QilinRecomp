// Replays and frame capture for the program (replay.hpp).
#include "nx/replay/replay.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>

#include "nx/replay/capture.hpp"
#include "nx/replay/clock.hpp"
#include "nx/replay/player.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"

namespace nx::replay {

void Clock::next_frame() {
    const uint64_t next = advance_by(frame_, 1);
    advance_to(next <= UINT64_MAX / kTicksPerFrame ? next * kTicksPerFrame : UINT64_MAX);
}

namespace {

void log_stderr(const char* line) { std::fprintf(stderr, "replay: %s\n", line); }

enum StateFlag : unsigned { kActive = 1, kHeadless = 2 };

struct State {
    std::mutex lock;
    std::condition_variable cv;
    std::atomic<void (*)(const char*)> log{log_stderr};
    std::atomic<unsigned> flags{0};
    Settings settings;
    bool started = false;
    std::shared_ptr<Player> player;
    void (*control_sink)(std::string_view, bool) = nullptr;
    void (*mouse_sink)(float, float) = nullptr;
    bool controls[std::size(kControls)]{};  // as the sink heard them last
    std::unique_ptr<Capture> capture;
    Clock clock;
    std::atomic<uint64_t> frames{0};  // presents (the guest's side)
    uint64_t shown = 0;      // presents the main thread has looked at
    uint64_t generation = 0;
    bool attached = false;   // the main thread calls shown()
    bool skipped_logged = false;
    bool end_logged = false;
    bool readback_failed = false;
};

State& state() {
    static State s;
    return s;
}

std::shared_ptr<Player> current_player() {
    State& s = state();
    std::lock_guard lock(s.lock);
    return s.player;
}

// HID borrows its source. Keep the adapter alive across replays and retain the
// individual player only for the duration of each input call.
struct ReplayPads final : hid::PadSource {
    qilin::host::PadState pad(int slot) const override {
        const auto p = current_player();
        return p ? p->pad(slot) : qilin::host::PadState{};
    }
    bool touch(float& x, float& y) const override {
        const auto p = current_player();
        return p && p->touch(x, y);
    }
    bool connected(int slot) const override {
        const auto p = current_player();
        return p && p->connected(slot);
    }
    void rumble(int, float, float) override {}
    std::vector<qilin::host::MotionReading> take_motion(int slot) override {
        std::vector<qilin::host::MotionReading> out;
        drain_motion(slot, out);
        return out;
    }
    void drain_motion(int slot, std::vector<qilin::host::MotionReading>& out) override {
        if (const auto p = current_player()) p->drain_motion(slot, out);
        else out.clear();
    }
};

void say(const std::string& line) { state().log.load(std::memory_order_relaxed)(line.c_str()); }

bool want_pictures(const State& s) {
    return s.capture || (s.player && s.player->wants_hashes());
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

void deliver_program_input(State& s) {
    if (!s.player) return;
    if (float dx, dy; s.mouse_sink && s.player->mouse_motion(dx, dy)) s.mouse_sink(dx, dy);
    if (s.control_sink)
        for (size_t i = 0; i < std::size(kControls); ++i)
            if (const bool held = s.player->control_held(kControls[i]); held != s.controls[i])
                s.control_sink(kControls[i], s.controls[i] = held);
}

void reset(State& s) {
    ++s.generation;
    s.settings = {};
    s.started = s.attached = s.skipped_logged = s.end_logged = false;
    s.readback_failed = false;
    s.player.reset();
    s.capture.reset();
    s.clock.reset();
    s.frames.store(0, std::memory_order_relaxed);
    s.shown = 0;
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
    if (settings.shot_index && settings.shot_dir.empty()) {
        error = "TOAD_SHOT_INDEX: needs a screenshot folder (TOAD_SHOTS)";
        return false;
    }
    options.shot_index = settings.shot_index;
    options.shot_limit = settings.shot_limit;
    options.shot_byte_limit = settings.shot_byte_limit;
    if ((options.shot_limit || options.shot_byte_limit) && settings.shot_dir.empty()) {
        error = std::string(options.shot_limit ? "TOAD_SHOT_LIMIT" : "TOAD_SHOT_BYTE_LIMIT") +
                ": needs a screenshot folder (TOAD_SHOTS)";
        return false;
    }
    return true;
}

}  // namespace

bool settings_from(const Getenv& get, Settings& out, std::string& error) {
    Settings parsed;
    auto value = [&](const char* name) -> std::string {
        const char* v = get ? get(name) : nullptr;
        return v ? std::string(v) : std::string();
    };
    const std::string replay = value("TOAD_REPLAY");
    parsed.active = !replay.empty() && replay != "0";
    if (parsed.active && replay != "1") parsed.script = replay;
    if (const std::string frames = value("TOAD_REPLAY_FRAMES"); !frames.empty()) {
        if (!parse_time(frames, parsed.end_frame) || !parsed.end_frame) {
            error = "TOAD_REPLAY_FRAMES: not a frame count: " + frames;
            return false;
        }
    }
    parsed.hashes = value("TOAD_PICTURE_HASHES");
    parsed.hash_frames = value("TOAD_HASH_FRAMES");
    parsed.shot_dir = value("TOAD_SHOTS");
    parsed.shot_frames = value("TOAD_SHOT_FRAMES");
    for (const auto& [name, target] : {std::pair{"TOAD_SHOT_LIMIT", &parsed.shot_limit},
                                      std::pair{"TOAD_SHOT_BYTE_LIMIT", &parsed.shot_byte_limit}}) {
        if (const auto amount = value(name); !amount.empty()) {
            const auto limit = qilin::rt::parse_integer<uint64_t>(amount);
            if (!limit) {
                error = std::string(name) + ": expected a nonnegative whole number";
                return false;
            }
            *target = *limit;
        }
    }
    if (const auto index = value("TOAD_SHOT_INDEX"); !index.empty()) {
        const auto enabled = qilin::rt::parse_switch(index);
        if (!enabled) {
            error = "TOAD_SHOT_INDEX: expected an on/off value";
            return false;
        }
        parsed.shot_index = *enabled;
    }
    const std::string headless = value("TOAD_HEADLESS");
    if (!headless.empty()) {
        const auto enabled = qilin::rt::parse_switch(headless);
        if (!enabled) {
            error = "TOAD_HEADLESS: expected an on/off value";
            return false;
        }
        parsed.headless = *enabled;
    }
    parsed.headless |= !parsed.hashes.empty() || !parsed.shot_dir.empty();
    Capture::Options check;
    if (!parse_capture_frames(parsed, check, error)) return false;
    out = std::move(parsed);
    error.clear();
    return true;
}

bool settings_from_args(const Getenv& get, std::span<const std::string> args, Settings& out,
                        std::vector<std::string>& game_args, std::string& error) {
    constexpr std::array options{
        std::pair{"--replay", "TOAD_REPLAY"},
        std::pair{"--replay-frames", "TOAD_REPLAY_FRAMES"},
        std::pair{"--picture-hashes", "TOAD_PICTURE_HASHES"},
        std::pair{"--hash-frames", "TOAD_HASH_FRAMES"},
        std::pair{"--shots", "TOAD_SHOTS"},
        std::pair{"--shot-frames", "TOAD_SHOT_FRAMES"},
        std::pair{"--shot-index", "TOAD_SHOT_INDEX"},
        std::pair{"--shot-limit", "TOAD_SHOT_LIMIT"},
        std::pair{"--shot-byte-limit", "TOAD_SHOT_BYTE_LIMIT"},
    };
    std::array<std::string, options.size()> values;
    std::vector<std::string> remaining;
    bool hash_selector = false, shot_selector = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const size_t equal = arg.find('=');
        const std::string_view name = arg.substr(0, equal);
        const auto option = std::find_if(options.begin(), options.end(), [&](const auto& item) { return name == item.first; });
        if (option == options.end()) {
            remaining.push_back(args[i]);
            continue;
        }
        std::string_view value;
        if (equal != arg.npos) value = arg.substr(equal + 1);
        else if (i + 1 < args.size() && !args[i + 1].starts_with('-') && args[i + 1] != "/?") value = args[++i];
        if (value.empty()) {
            error = std::string(name) + " needs a value";
            return false;
        }
        values[size_t(option - options.begin())] = value;
        hash_selector |= name == "--hash-frames";
        shot_selector |= name == "--shot-frames";
    }
    const auto merged = [&](const char* variable) -> const char* {
        for (size_t i = 0; i < options.size(); ++i)
            if (!values[i].empty() && std::string_view(variable) == options[i].second) return values[i].c_str();
        return get ? get(variable) : nullptr;
    };
    Settings parsed;
    if (!settings_from(merged, parsed, error)) {
        for (size_t i = 0; i < options.size(); ++i) {
            const std::string prefix = std::string(options[i].second) + ":";
            if (!values[i].empty() && error.starts_with(prefix)) {
                error.replace(0, prefix.size() - 1, options[i].first);
                break;
            }
        }
        return false;
    }
    if (hash_selector && parsed.hashes.empty()) {
        error = "--hash-frames needs --picture-hashes or TOAD_PICTURE_HASHES";
        return false;
    }
    if (shot_selector && parsed.shot_dir.empty()) {
        error = "--shot-frames needs --shots or TOAD_SHOTS";
        return false;
    }
    out = std::move(parsed);
    game_args = std::move(remaining);
    return true;
}

void set_log(void (*log)(const char*)) { state().log.store(log ? log : log_stderr, std::memory_order_relaxed); }

bool start(const Settings& settings, std::string& error) {
    Capture::Options options;
    if (!parse_capture_frames(settings, options, error)) return false;
    std::shared_ptr<Player> player;
    if (settings.active) {
        Script script;
        if (!settings.script.empty() && !load_script(qilin::native_path(settings.script), script, error)) {
            error = settings.script + ": " + error;
            return false;
        }
        player = std::make_shared<Player>(std::move(script), settings.by_position);
    }
    State& s = state();
    const std::lock_guard l(s.lock);
    std::unique_ptr<Capture> capture;
    if (!settings.hashes.empty() || !settings.shot_dir.empty()) {
        options.hashes = settings.hashes;
        options.shot_dir = qilin::native_path(settings.shot_dir);
        capture = std::make_unique<Capture>(std::move(options), [](const std::string& line) { say(line); });
        if (!capture->ok()) {
            error = capture->error();
            return false;
        }
    }
    reset(s);
    s.capture = std::move(capture);
    s.settings = settings;
    s.player = std::move(player);
    s.settings.headless |= s.capture != nullptr || (s.player && s.player->wants_hashes());
    s.started = true;
    s.flags.store((s.settings.active ? kActive : 0u) | (s.settings.headless ? kHeadless : 0u), std::memory_order_release);
    error.clear();
    return true;
}

bool settings_from_environment(Settings& settings, std::string& error, std::vector<std::string>* args) {
    const auto get = [](const char* name) -> const char* {
#if defined(_WIN32)
        static thread_local std::string utf8;
        utf8 = qilin::utf8_path(qilin::rt::environment_path(name));
        return utf8.c_str();
#else
        return std::getenv(name);
#endif
    };
    return args ? settings_from_args(get, *args, settings, *args, error) : settings_from(get, settings, error);
}

bool start_reported(const Settings& settings) {
    std::string error;
    if (!start(settings, error)) {
        say(error);
        return false;
    }
    if (settings.active)
        say("TOAD_REPLAY: fixed clocks (19.2 MHz from 0, 2026-01-01 UTC), input from " +
            (settings.script.empty() ? std::string("nobody") : settings.script));
    if (!settings.hashes.empty() || !settings.shot_dir.empty())
        say("pictures: hashes " + (settings.hashes.empty() ? std::string("off") : settings.hashes) +
            ", PNGs " + (settings.shot_dir.empty() ? std::string("off") : settings.shot_dir));
    std::optional<uint64_t> end;
    {
        State& s = state();
        const std::lock_guard lock(s.lock);
        end = end_frame(s);
    }
    if (end) say("the run ends at frame " + std::to_string(*end));
    return true;
}

bool start_from_env(std::vector<std::string>* args) {
    Settings settings;
    std::string error;
    if (!settings_from_environment(settings, error, args)) {
        say(error);
        return false;
    }
    return start_reported(settings);
}

void stop() {
    State& s = state();
    const std::lock_guard l(s.lock);
    s.flags.store(0, std::memory_order_release);
    reset(s);
}

bool active() { return (state().flags.load(std::memory_order_acquire) & kActive) != 0; }
bool capturing() {
    State& s = state();
    const std::lock_guard lock(s.lock);
    return want_pictures(s);
}
bool headless() { return (state().flags.load(std::memory_order_acquire) & kHeadless) != 0; }
nx::hid::PadSource* pad_source() {
    static ReplayPads pads;
    return active() ? &pads : nullptr;
}

uint64_t system_tick() { return state().clock.tick(); }
int64_t posix_seconds() { return state().clock.posix_seconds(); }
uint64_t clock_now() { return state().clock.peek(); }
void clock_advance_to(uint64_t tick) { state().clock.advance_to(tick); }

void set_control_sink(void (*sink)(std::string_view name, bool held)) {
    State& s = state();
    const std::lock_guard l(s.lock);
    s.control_sink = sink;
}

void set_mouse_sink(void (*sink)(float dx, float dy)) {
    State& s = state();
    const std::lock_guard l(s.lock);
    s.mouse_sink = sink;
}

void on_present() {
    State& s = state();
    std::unique_lock l(s.lock);
    if (!s.started) return;
    const uint64_t last = s.frames.load(std::memory_order_relaxed);
    const uint64_t f = last == UINT64_MAX ? last : last + 1;
    if (s.settings.active) s.clock.next_frame();
    if (s.player) s.player->on_present();
    const bool script_hash = s.player && s.player->wants_hashes();
    const bool input_after_picture = s.attached && script_hash;
    if (!input_after_picture) deliver_program_input(s);
    s.frames.store(f, std::memory_order_relaxed);
    if (!s.attached) return;
    if (!script_hash && !s.capture) return;
    const bool capture_frame = s.capture && s.capture->wants(f, s.player && s.player->has_shot(f));
    const auto end = end_frame(s);
    if (!script_hash && !capture_frame && (!end || f < *end)) return;
    // A requested picture must be taken before the next present can replace it.
    const uint64_t generation = s.generation;
    for (int waited = 0; s.generation == generation && s.started && s.attached && s.shown < f; ) {
        if (s.cv.wait_for(l, std::chrono::seconds(10)) == std::cv_status::timeout)
            say("frame " + std::to_string(f) + ": waiting " + std::to_string(waited += 10) + " s for its picture");
    }
    // The picture can start a control or mouse action for this frame, even if it only lasts one frame.
    if (input_after_picture && s.generation == generation) deliver_program_input(s);
}

void mark(std::string_view name) {
    State& s = state();
    const std::lock_guard l(s.lock);
    if (s.player) s.player->mark(name);
}

uint64_t frame() { return state().frames.load(std::memory_order_relaxed); }

void attach_display() {
    State& s = state();
    const std::lock_guard l(s.lock);
    s.attached = true;
}

void shown(uint64_t presented, const std::function<std::vector<uint8_t>()>& read_back, uint32_t width, uint32_t height) {
    State& s = state();
    std::unique_lock l(s.lock);
    if (!s.started || presented <= s.shown) return;
    const bool pictures = want_pictures(s);
    // The renderer can finish a frame before the guest publishes its script actions for it.
    if (s.attached && pictures && presented > s.frames.load(std::memory_order_relaxed)) return;
    if (!s.attached && pictures && presented > s.shown + 1 && !s.skipped_logged) {
        say("frames " + std::to_string(s.shown + 1) + " to " + std::to_string(presented - 1) +
            " shown without their pictures taken (attach_display: lockstep)");
        s.skipped_logged = true;
    }
    const std::vector<std::string> shots = s.player && !s.settings.shot_dir.empty() ? s.player->shots(presented)
                                                                                 : std::vector<std::string>{};
    const bool wanted = (s.capture && s.capture->wants(presented, !shots.empty())) || (s.player && s.player->wants_hashes());
    if (wanted) {
        // (The guest waits for this frame in on_present, or has run on without lockstep: either way the lock isn't
        // needed for the read back.)
        const uint64_t generation = s.generation;
        l.unlock();
        std::vector<uint8_t> rgba;
        bool read_error = false;
        try {
            if (read_back) rgba = read_back();
        } catch (const std::exception&) {
            read_error = true;
        }
        l.lock();
        if (s.generation != generation || presented <= s.shown) return;
        const uint64_t pixels = uint64_t{width} * height;
        if (!width || !height || pixels > rgba.size() / 4 || read_error) {
            s.readback_failed = true;
            say("frame " + std::to_string(presented) + (read_error ? ": picture readback failed" : ": no picture to read back"));
        } else {
            const std::span<const uint8_t> picture(rgba.data(), static_cast<size_t>(pixels) * 4);
            const bool script_hash = s.player && s.player->wants_hashes();
            const uint64_t hash = s.capture ? s.capture->picture(presented, width, height, picture, shots, script_hash)
                                            : picture_hash(picture);
            if (script_hash) s.player->picture_hash(presented, hash);
        }
    }
    s.shown = std::max(s.shown, presented);
    s.cv.notify_all();
}

bool capture_failed() {
    State& s = state();
    const std::lock_guard l(s.lock);
    return s.readback_failed || (s.capture && s.capture->failed());
}

bool finished() {
    State& s = state();
    const std::lock_guard l(s.lock);
    const auto end = end_frame(s);
    // The display can see a new frame before the guest reaches on_present().
    const uint64_t total = s.frames.load(std::memory_order_relaxed);
    const uint64_t reached = s.attached ? std::min(s.shown, total) : total;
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
