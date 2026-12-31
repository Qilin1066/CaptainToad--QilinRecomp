#include "qilin/host/audio.hpp"
#include "qilin/host/display_names.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/program_name.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>

namespace qilin::host {

namespace {
// Through the host's fatal path (vulkan.hpp's die), so the message reaches the log.
[[noreturn]] void fail(const char* what) { die("sound: %s: %s", what, SDL_GetError()); }
// SDL holds this recursive lock while calling feed(). Public methods take
// the lifecycle mutex before this lock; callbacks never take that mutex.
struct StreamLock {
    SDL_AudioStream* stream;
    explicit StreamLock(SDL_AudioStream* s) : stream(s && SDL_LockAudioStream(s) ? s : nullptr) {}
    ~StreamLock() { if (stream) SDL_UnlockAudioStream(stream); }
    explicit operator bool() const { return stream != nullptr; }
};
// The device `stream` plays on, as it is now. While playing only from its own callback, which has the device
// (playing_device.hpp).
PlayingDevice::Format device_of(SDL_AudioStream* stream) {
    SDL_AudioSpec spec{};
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream), &spec, &frames)) return {};
    return {spec.freq, frames, spec.channels};
}
// SDL's audio subsystem started and stopped one at a time: its count isn't locked, and the settings menu lists the
// devices (main thread) while the sound thread may reopen its output (a device unplugged), so two counts at once could
// lose one and shut audio down under the stream playing.
std::mutex g_subsystem;
bool init_audio() {
    const std::lock_guard lock(g_subsystem);
    return SDL_InitSubSystem(SDL_INIT_AUDIO);
}
void quit_audio() {
    const std::lock_guard lock(g_subsystem);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
}
// The period hint is process-wide: only the open that asked for it may see its passing value. (A lock of its own:
// an open takes long, and what only counts the subsystem doesn't wait for it.)
std::mutex g_period_hint;
struct AudioReference { ~AudioReference() { quit_audio(); } };
struct PlaybackNames {
    std::vector<SDL_AudioDeviceID> ids;
    std::vector<std::string> raw, labels;
    std::string error;
};

PlaybackNames enumerate_playback() {
    PlaybackNames out;
    int count = 0;
    const std::unique_ptr<SDL_AudioDeviceID, decltype(&SDL_free)> ids(SDL_GetAudioPlaybackDevices(&count), SDL_free);
    if (!ids) {
        out.error = SDL_GetError();
        return out;
    }
    out.ids.reserve(static_cast<size_t>(count));
    out.raw.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        const SDL_AudioDeviceID id = ids.get()[i];
        if (const char* name = SDL_GetAudioDeviceName(id); name && *name) {
            out.ids.push_back(id);
            out.raw.emplace_back(name);
        }
    }
    out.labels = out.raw;
    number_display_names(out.labels, "Sound device");
    return out;
}

AudioOut::PlaybackDevice playback_format(SDL_AudioDeviceID id, std::string name) {
    AudioOut::PlaybackDevice result{std::move(name)};
    SDL_AudioSpec spec{};
    int period_frames = 0;
    if (SDL_GetAudioDeviceFormat(id, &spec, &period_frames)) {
        result.sample_rate = spec.freq;
        result.channels = spec.channels;
        result.period_frames = period_frames;
    }
    return result;
}
size_t frames_of(double ms, unsigned rate) {
    constexpr size_t limit = std::numeric_limits<ptrdiff_t>::max() / (2 * sizeof(int16_t));
    const double frames = ms / 1000.0 * double(rate);
    if (!(frames > 0)) return 0;
    return frames < double(limit) ? static_cast<size_t>(frames) : limit;
}
// SDL_EVENT_AUDIO_DEVICE_REMOVED: SDL keeps a removed device's streams going (a "zombie" that takes the sound and
// drops it) and says so only with this event, which may come on any thread: it only sets flags here.
bool SDLCALL removal_watch(void* self, SDL_Event* event) {
    if (event->type == SDL_EVENT_AUDIO_DEVICE_REMOVED && !event->adevice.recording)
        static_cast<AudioOut*>(self)->device_removed(event->adevice.which);
    return true;
}
}  // namespace

namespace {
AudioShape unpack_shape(uint32_t bits) { return {(bits & 256) != 0, (bits & 512) != 0, int(bits & 255) - 100}; }
}  // namespace

struct AudioOut::Opening {
    bool default_first = false, named_only = false;
    unsigned rate = 0, channels = 2;
    // What came of it. `started`: it holds SDL's audio (a reference of its own, given to audio_initialized_).
    SDL_AudioStream* stream = nullptr;
    bool started = false, named = false, listed = false;
    std::string named_error, error;  // (SDL's error text belongs to the thread that got it)
    std::atomic<bool> done{false};
    std::thread thread;
};

AudioOut::AudioOut(std::string device, unsigned latency_ms)
    : device_(std::move(device)), latency_ms_(std::clamp(latency_ms, kLeastLatencyMs, kMostLatencyMs)) {
    rate_ = 48000;  // what the console's renderer makes: a stream opened at another rate was set again at the first sound
    (void)SDL_AddEventWatch(removal_watch, this);
    Opening first;
    first.rate = rate_, first.channels = channels_;
    run_opening(first);
    (void)finish_opening(first);
}

void AudioOut::device_removed(uint32_t which) {
    if (which == 0 || which != stream_device_.load(std::memory_order_acquire)) return;
    if (!failed_.exchange(true, std::memory_order_acq_rel))
        note("sound: the output device was disconnected: reopening playback");
}

std::vector<std::string> AudioOut::playback_devices() {
    if (!init_audio()) return {};
    const AudioReference reference;
    return enumerate_playback().labels;
}

AudioOut::PlaybackInventory AudioOut::playback_inventory() {
    PlaybackInventory result;
    if (!init_audio()) {
        result.error = SDL_GetError();
        return result;
    }
    const AudioReference reference;
    auto playback = enumerate_playback();
    if (!playback.error.empty()) {
        result.error = std::move(playback.error);
        return result;
    }
    if (const char* driver = SDL_GetCurrentAudioDriver()) result.driver = driver;
    constexpr SDL_AudioDeviceID fallback = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    if (const char* name = SDL_GetAudioDeviceName(fallback)) result.automatic = playback_format(fallback, name);
    result.devices.reserve(playback.ids.size());
    for (size_t i = 0; i < playback.ids.size(); ++i)
        result.devices.push_back(playback_format(playback.ids[i], std::move(playback.labels[i])));
    return result;
}

void AudioOut::close() {
    callback_stream_.store(nullptr, std::memory_order_release);
    stream_device_.store(0, std::memory_order_release);
    // The callback never takes device_mutex_, so joining it here cannot
    // invert the public-method lock order (device mutex -> SDL stream).
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
    queue_.clear();
    if (audio_initialized_) quit_audio();
    audio_initialized_ = false;
}

void AudioOut::unavailable(const char* reason, const std::string& detail) {
    if (!warned_) note("sound unavailable: %s: %s (retrying)", reason, detail.c_str());
    warned_ = true;
    ++open_failures_;
    retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
}

void AudioOut::mark_failed(const char* reason) {
    // SDL errors are thread-local: report them on the callback/producer that
    // saw the failure, before the next producer schedules reopening.
    if (!failed_.exchange(true, std::memory_order_acq_rel))
        note("sound stream failure: %s: %s", reason, SDL_GetError());
}

static std::vector<SDL_AudioDeviceID> playback_candidates(const std::string& wanted) {
    const auto playback = enumerate_playback();
    std::vector<SDL_AudioDeviceID> candidates;
    for (size_t i = 0; i < playback.ids.size(); ++i) {
        if (wanted == playback.raw[i]) candidates.push_back(playback.ids[i]);
        else if (wanted == playback.labels[i]) return {playback.ids[i]};
    }
    return candidates;
}

SDL_AudioStream* AudioOut::start_shared_stream(uint32_t on, unsigned channels, unsigned rate) {
    const SDL_AudioSpec spec{SDL_AUDIO_F32, static_cast<int>(channels), static_cast<int>(rate)};
    const SDL_AudioStreamCallback feed_it = [](void* self, SDL_AudioStream* stream, int additional, int) {
        static_cast<AudioOut*>(self)->feed(stream, additional);
    };
    // A latency under the default needs a device that takes less at a time than the system's usual
    // 10 ms (the target is at least twice a period and 10 ms: audio_limits): a period that fits the
    // latency asked for, 2 to 10 ms in whole milliseconds of the device's rate, which WASAPI's shared
    // mode grants down to its driver's least (IAudioClient3) and the other systems' drivers likewise.
    // One that refuses it is opened with its own. (SDL_AUDIO_DEVICE_SAMPLE_FRAMES set by hand wins.)
    // (Billy Hatcher's.)
    // (Paused meanwhile, it plays silence until push takes it: feed gives sound to the stream taken only.)
    const auto start = [](SDL_AudioStream* candidate) -> SDL_AudioStream* {
        if (!candidate || SDL_ResumeAudioStreamDevice(candidate)) return candidate;
        const std::string error = SDL_GetError();
        SDL_DestroyAudioStream(candidate);
        SDL_SetError("%s", error.c_str());
        return nullptr;
    };
    const std::lock_guard lock(g_period_hint);
    if (latency_ms_ < kDefaultLatencyMs && !SDL_GetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES)) {
        SDL_AudioSpec own{};
        const int freq = SDL_GetAudioDeviceFormat(on, &own, nullptr) && own.freq > 0 ? own.freq : 48000;
        const int ms = std::clamp((int(latency_ms_) - 10) / 2, 2, 10);
        const std::string frames = std::to_string(int64_t(freq) * ms / 1000);
        if (SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames.c_str())) {
            SDL_AudioStream* candidate = SDL_OpenAudioDeviceStream(on, &spec, feed_it, this);
            SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES);
            if (auto* started = start(candidate)) return started;
        }
    }
    return start(SDL_OpenAudioDeviceStream(on, &spec, feed_it, this));
}

void AudioOut::adopt_shared_stream(SDL_AudioStream* stream) {
    fade_out(60);  // (the old device may be gone)
    // Only the chosen stream can read the queue. Stop the old callback
    // before resetting it, after the replacement has started successfully.
    callback_stream_.store(nullptr, std::memory_order_release);
    stream_device_.store(0, std::memory_order_release);
    if (stream_) SDL_DestroyAudioStream(stream_);
    stream_ = stream;
    failed_.store(false, std::memory_order_release);
    stream_device_.store(SDL_GetAudioStreamDevice(stream_), std::memory_order_release);
    queue_.clear();
    const PlayingDevice::Format device = device_of(stream_);  // (just opened)
    playing_on_.set(device);
    device_period_ms_ = 0, device_rate_ = 0;
    if (device.known()) device_rate_ = unsigned(device.rate), device_period_ms_ = double(device.frames) * 1000.0 / double(device.rate);
    apply_limits();
    steering_.restart(target_ms_);
    transitions_.set_rate(rate_);
    gain_ramp_.set_rate(rate_);
    shaper_.set_rate(rate_);
    band_limit_.set(rate_, device_rate_);
    applied_gain_ = gain_.load(std::memory_order_relaxed);
    gain_ramp_.jump(applied_gain_);  // (no callback yet: nothing sounding)
    applied_shape_ = shape_.load(std::memory_order_relaxed);
    shaper_.jump(unpack_shape(applied_shape_));
    discontinuity_ = false;
    fed_at_ = pushed_at_ = opened_at_ = std::chrono::steady_clock::now();
    feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    preferred_probe_ns_ = SDL_GetTicksNS() + (uint64_t{1'000'000'000} << preferred_backoff_);
    callback_stream_.store(stream_, std::memory_order_release);
}

// While the default plays for the settings' device: is that one listed again? It is then opened aside
// (open_aside), the default playing on until it is there.
void AudioOut::look_for_preferred(uint64_t now) {
    if (opening_ || !stream_ || paused_ || device_.empty() || using_named_device_ || now < preferred_probe_ns_) return;
    preferred_probe_ns_ = now + 1'000'000'000;
    // Gone from the list: the next one listed is a fresh connection, looked for every second.
    if (playback_candidates(device_).empty()) preferred_backoff_ = 0;
    else open_aside(true);
}

// Any thread, one at a time: only what doesn't change while the object lives (device_, latency_ms_) is read here.
void AudioOut::run_opening(Opening& o) {
    SDL_SetHint(SDL_HINT_APP_NAME, app_title());  // the stream's name in the system's volume mixer
    o.started = init_audio();
    if (!o.started) {
        o.error = SDL_GetError();
        o.done.store(true, std::memory_order_release);
        return;
    }
    // The device asked for, if it's there (Billy Hatcher's); else the system's default, which SDL
    // moves to the new default device when the system's changes.
    // Try the default first after a named device failed. If the default
    // still cannot start, the named output may already be usable again.
    if (o.default_first) o.stream = start_shared_stream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, o.channels, o.rate);
    if (!o.stream && !device_.empty()) {
        const auto choices = playback_candidates(device_);
        o.listed = !choices.empty();
        for (const auto id : choices)
            if ((o.stream = start_shared_stream(id, o.channels, o.rate))) {
                o.named = true;
                break;
            }
        if (!o.stream) o.named_error = SDL_GetError();
    }
    if (!o.stream && !o.default_first && !o.named_only)
        o.stream = start_shared_stream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, o.channels, o.rate);
    if (!o.stream) o.error = SDL_GetError();
    o.done.store(true, std::memory_order_release);
}

// device_mutex_ held (or the constructor), run_opening done.
bool AudioOut::finish_opening(Opening& o) {
    if (o.started) {
        if (audio_initialized_) quit_audio();  // (one reference to SDL's audio is enough)
        audio_initialized_ = true;
    }
    if (o.stream && o.channels != channels_) {  // the layout changed meanwhile: opened again with the new one
        SDL_DestroyAudioStream(o.stream);
        o.stream = nullptr;
        return stream_ != nullptr;
    }
    if (o.named_only) {
        preferred_probe_ns_ = SDL_GetTicksNS() + 1'000'000'000;
        if (!o.stream) {
            // Listed but refusing to open (held by another program, say): the tries come further apart.
            if (o.listed) {
                preferred_backoff_ = std::min(preferred_backoff_ + 1, 5u);
                preferred_probe_ns_ = SDL_GetTicksNS() + (uint64_t{1'000'000'000} << preferred_backoff_);
            } else {
                preferred_backoff_ = 0;
            }
            return stream_ != nullptr;
        }
    } else if (!device_.empty() && !o.named && !o.default_first) {
        if (o.listed) {
            preferred_backoff_ = std::min(preferred_backoff_ + 1, 5u);  // (look_for_preferred's wait)
            note("the settings' sound device \"%s\" can't be opened (%s): using the system's default", device_.c_str(),
                 o.named_error.c_str());
        } else if (!warned_) {
            note("the settings' sound device \"%s\" isn't connected: using the system's default", device_.c_str());
        }
    }
    if (!o.stream) {
        unavailable(o.started ? "no playback device" : "SDL audio cannot start", o.error);
        close();
        return false;
    }
    using_named_device_ = o.named;  // (its wait is cleared once it has played: push)
    prefer_default_ = false;
    rate_ = o.rate;  // (push sets the stream to another rate it is given)
    adopt_shared_stream(o.stream);
    if (o.named_only) note("returned to the preferred output %s", device_.c_str());
    if (warned_) {
        note("sound output recovered");
        ++recoveries_;
        warned_ = false;
    }
    return true;
}

// Opening a device can take half a second (a Bluetooth headset waking up) and push is on one of the
// game's threads: a thread of its own opens it, and push takes the stream once it is there. (Simpsons
// Road Rage's.) device_mutex_ held.
void AudioOut::open_aside(bool named_only) {
    if (opening_) return;
    opening_ = std::make_unique<Opening>();
    opening_->named_only = named_only, opening_->rate = rate_, opening_->channels = channels_;
    opening_->default_first = !named_only && prefer_default_;
    try {
        opening_->thread = std::thread([this, o = opening_.get()] { run_opening(*o); });
    } catch (const std::system_error&) {  // no thread to be had: here, then
        run_opening(*opening_);
        collect_opening();
    }
}

void AudioOut::collect_opening() {
    if (!opening_ || !opening_->done.load(std::memory_order_acquire)) return;
    const std::unique_ptr<Opening> o = std::move(opening_);
    if (o->thread.joinable()) o->thread.join();
    (void)finish_opening(*o);
}

AudioOut::~AudioOut() {
    SDL_RemoveEventWatch(removal_watch, this);
    const std::lock_guard lock(device_mutex_);
    if (opening_) {
        if (opening_->thread.joinable()) opening_->thread.join();
        if (opening_->stream) SDL_DestroyAudioStream(opening_->stream);
        if (opening_->started) quit_audio();
        opening_.reset();
    }
    fade_out(250);
    close();
}

// The device's thread: SDL needs `bytes` more of the stream's own format.
void AudioOut::feed(SDL_AudioStream* stream, int bytes) {
    if (callback_stream_.load(std::memory_order_acquire) != stream) return;
    feeds_.fetch_add(1, std::memory_order_relaxed);  // (alive: push's look)
    playing_on_.set(device_of(stream));
    if (bytes <= 0) return;
    const size_t bytes_per_frame = channels_ * sizeof(float);  // (channels_ changes only with the stream closed)
    const size_t frames = (static_cast<size_t>(bytes) + bytes_per_frame - 1) / bytes_per_frame;
    if (frames > static_cast<size_t>(std::numeric_limits<int>::max()) / bytes_per_frame ||
        frames > feeding_.max_size() / channels_) {
        SDL_SetError("audio callback requested too many samples");
        mark_failed("invalid audio request");
        return;
    }
    try {
        feeding_.resize(frames * channels_);
        mixing_.resize(frames * channels_);
    } catch (const std::bad_alloc&) {
        SDL_OutOfMemory();
        mark_failed("cannot allocate audio callback buffer");
        return;
    }
    callbacks_.fetch_add(1, std::memory_order_relaxed);
    bool ran_dry;
    const size_t n = queue_.pull(feeding_.data(), frames, ran_dry);
    if (ran_dry) empty_.fetch_add(1, std::memory_order_relaxed), dry_runs_.fetch_add(1, std::memory_order_relaxed);
    // Everything asked for is given, what the queue lacks as silence: a gap's edges and a trim of
    // the queue are ramped over 2 ms (AudioTransitions) instead of clicking, and SDL's resampler
    // runs on through the gap rather than keeping old sound for when it ends.
    transitions_.process(feeding_.data(), n, frames, discontinuity_, channels_);
    discontinuity_ = false;
    if (const uint32_t shape = shape_.load(std::memory_order_relaxed); shape != applied_shape_) {
        applied_shape_ = shape;
        shaper_.set(unpack_shape(shape));
    }
    // In floating point from here to the device: rounded to 16 bits again after the volume, a game played at a tenth of
    // it had the noise of a 12-bit recording. At full volume the samples are the game's own.
    std::copy(feeding_.begin(), feeding_.end(), mixing_.begin());
    shaper_.process(mixing_.data(), frames, channels_);
    gain_ramp_.process(mixing_.data(), frames, channels_);
    band_limit_.process(mixing_.data(), frames, channels_);
    for (float& sample : mixing_) sample *= 1.0f / 32768.0f;
    if (!SDL_PutAudioStreamData(stream, mixing_.data(), static_cast<int>(frames * bytes_per_frame))) mark_failed("cannot queue samples");
}

void AudioOut::push(const int16_t* lr, size_t frames, unsigned rate, unsigned channels) {
    if (!frames) return;
    if (!lr || rate == 0 || rate > 192000 || channels == 0 || channels > 8 ||
        frames > size_t(std::numeric_limits<int>::max()) / (2 * channels))
        fail("invalid sound buffer, sample rate or channel count");
    const std::lock_guard device_lock(device_mutex_);
    if (paused_) return;
    if (channels != channels_) {  // another layout (5.1 chosen or left in the settings): the stream opened again
        close();
        channels_ = channels;
        queue_.set_channels(channels);
    }
    // A device chosen by name that is unplugged (a USB card pulled, a Bluetooth headset gone) just
    // goes quiet, with no error: SDL moves only a stream on the default device. Its callback
    // silent for a second while the game kept pushing, it is given up for the system's default
    // (Billy Hatcher's keep_playing). A push 250 ms or more after the last (the computer asleep, a
    // long load) starts the look again: then the device isn't the one that stopped.
    const auto now = std::chrono::steady_clock::now();
    // A named device that has played for kPreferredHealthy clears its wait (look_for_preferred).
    if (!stream_) {
        fed_at_ = now;
    } else if (const uint64_t feeds = feeds_.load(std::memory_order_relaxed);
               feeds != feeds_seen_ || now - pushed_at_ >= std::chrono::milliseconds(250)) {
        if (feeds != feeds_seen_ && using_named_device_ && now - opened_at_ >= kPreferredHealthy) preferred_backoff_ = 0;
        feeds_seen_ = feeds, fed_at_ = now;
        // (On the default, later: SDL moves its streams to a new default itself, and asks for nothing while that one opens.)
    } else if (now - fed_at_ > std::chrono::milliseconds(using_named_device_ ? 1000 : 2500)) {
        note("sound: the device stopped asking for sound (unplugged?): reopening playback");
        failed_.store(true, std::memory_order_release);
        fed_at_ = now;
    }
    pushed_at_ = now;
    if (failed_.exchange(false, std::memory_order_acq_rel)) {
        prefer_default_ = stream_ && using_named_device_;
        // A named device that opened but failed or went quiet waits longer before it is taken back
        // (a listed device that never asks for sound would otherwise swap with the default every ~2 s).
        if (prefer_default_ && now - opened_at_ < kPreferredHealthy) preferred_backoff_ = std::min(preferred_backoff_ + 1, 5u);
        // Opened again at once (the system's default first, where a named device failed): the second's
        // wait before any reopen made each failure at least a second of silence. Only a stream
        // failing again within the second waits.
        unavailable("the audio stream failed", SDL_GetError());
        if (now - stream_failed_at_ >= std::chrono::seconds(1)) retry_at_ = {};
        stream_failed_at_ = now;
        close();
    }
    collect_opening();
    if (!stream_) {
        // (Not while one is being opened: that one is made for the rate it was asked at, and the change below follows.)
        if (!opening_) rate_ = rate;
        if (!opening_ && now >= retry_at_) open_aside(false);
        if (!stream_) {
            outage_us_ += uint64_t(frames) * 1'000'000u / rate;
            return;
        }
    }
    apply_gain();
    look_for_preferred(SDL_GetTicksNS());
    // SDL moves a stream on the system's default device to the new default when the system's
    // changes, and that device takes its sound in pieces of its own size: the period asked for at
    // open (a short one for a low latency) isn't asked of it. The queue's target follows the period,
    // read again twice a second, so a longer one doesn't run it dry until a restart; what is queued
    // stays. (As its own callbacks last had it: asked here, SDL waited for the device, playing_device.hpp.)
    double period = 0;
    unsigned device_rate = 0;
    if (now - period_read_at_ >= std::chrono::milliseconds(500)) {
        period_read_at_ = now;
        if (const PlayingDevice::Format device = playing_on_.get(); device.known())
            period = double(device.frames) * 1000.0 / double(device.rate), device_rate = unsigned(device.rate);
    }
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        mark_failed("cannot lock the audio stream");
        return;
    }
    if (device_rate && device_rate != device_rate_) band_limit_.set(rate_, device_rate_ = device_rate);
    if (period > 0 && std::fabs(period - device_period_ms_) >= 0.5) {
        const double was = device_period_ms_;
        set_device_period(period);
        note("sound: the device's period is now %.1f ms (was %.1f): aiming for %.1f ms queued", period, was,
                     target_ms_);
    }
    // The buffer-ahead: more after each dry run (the next hold-up of that length is covered), less
    // after a calm half minute. What is queued stays; the speed steering moves it to the new target.
    const uint64_t dries = dry_runs_.load(std::memory_order_relaxed);
    bool resized = ahead_.ran_dry(double(latency_ms_), now, dries - dry_seen_);
    dry_seen_ = dries;
    resized |= ahead_.calm(now);
    if (resized) {
        apply_limits();
        note("sound: aiming for %.1f ms queued (%.0f ms more for the dry runs)", target_ms_,
                     ahead_.extra_ms());
    }
    size_t before, dropped;
    {
        if (rate != rate_) {  // what is queued was made for the old rate: it goes
            if (!SDL_ClearAudioStream(stream_)) { mark_failed("cannot clear old samples"); return; }
            steering_.refill(target_ms_);
            const SDL_AudioSpec spec{SDL_AUDIO_F32, static_cast<int>(channels_), static_cast<int>(rate)};
            if (!SDL_SetAudioStreamFormat(stream_, &spec, nullptr)) { mark_failed("cannot change format"); return; }
            if (!SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f)) { mark_failed("cannot reset rate correction"); return; }
            steering_.took(1.0);
            rate_ = rate;
            transitions_.set_rate(rate_);
            gain_ramp_.set_rate(rate_);
            shaper_.set_rate(rate_);
            band_limit_.set(rate_, device_rate_);
            discontinuity_ = false;
            queue_.clear();
            queue_.set_limits(frames_of(target_ms_, rate_), frames_of(cap_ms_, rate_));
        }
        before = queue_.size();
        try {
            dropped = queue_.push(lr, frames);
        } catch (const std::bad_alloc&) {
            SDL_OutOfMemory();
            mark_failed("cannot grow the audio queue");
            outage_us_ += uint64_t(frames) * 1'000'000u / rate;
            return;
        }
    }
    if (dropped) {
        discontinuity_ = true;  // (under the stream's lock, as feed is)
        ++dropped_;
        dropped_us_ += uint64_t(dropped) * 1'000'000u / rate;
        steering_.refill(target_ms_);
    }
    const double ms = double(before) * 1000.0 / double(rate);
    double ratio;
    if (steering_.pushed(dropped ? target_ms_ : ms, target_ms_, speed_.load(std::memory_order_relaxed), ratio)) {
        if (!SDL_SetAudioStreamFrequencyRatio(stream_, static_cast<float>(ratio))) { mark_failed("cannot change rate correction"); return; }
        steering_.took(ratio);
    }
    const auto us = static_cast<uint32_t>(std::min(ms * 1000.0, double(UINT32_MAX)));
    sum_us_ += us;
    ++pushes_;
    max_us_ = std::max(max_us_, us);
}

void AudioOut::set_volume(unsigned percent, bool muted) {
    gain_.store(muted ? 0.0f : float(std::min(percent, 100u)) / 100.0f, std::memory_order_relaxed);
    const std::unique_lock device_lock(device_mutex_, std::try_to_lock);
    if (device_lock) apply_gain();  // (held: the push holding it, or the next, takes the new volume)
}

void AudioOut::set_shape(const AudioShape& s) {
    shape_.store(uint32_t(std::clamp(s.balance, -100, 100) + 100) | (s.mono ? 256u : 0u) | (s.night ? 512u : 0u),
                 std::memory_order_relaxed);
}

// Under device_mutex_: the volume last asked for, on the samples over 10 ms (feed).
void AudioOut::apply_gain() {
    const float gain = gain_.load(std::memory_order_relaxed);
    if (gain == applied_gain_ || !stream_) return;  // (no stream: taken as one opens)
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        mark_failed("cannot lock the audio stream");
        return;
    }
    applied_gain_ = gain;
    gain_ramp_.set(gain);
}

// Stopped or closed in the middle of a wave, the sound ends in a click: the volume goes to nothing first (10 ms, taken by
// the device's next piece or two). A device that has stopped asking isn't waited for long. (60 ms for every device was too
// little for one that takes its sound in large pieces, and on a busy computer.)
void AudioOut::fade_out(double at_most_ms) {
    if (!stream_ || paused_ || failed_.load(std::memory_order_acquire)) return;
    {
        const StreamLock stream_lock(stream_);
        if (!stream_lock || !queue_.playing()) return;
        gain_ramp_.set(0.0f);
    }
    const uint64_t until = SDL_GetTicksNS() + uint64_t(std::max(at_most_ms, std::min(3 * device_period_ms_, 500.0)) * 1e6);
    for (;;) {
        SDL_Delay(2);
        const StreamLock stream_lock(stream_);
        if (!stream_lock || gain_ramp_.now() == 0.0f || SDL_GetTicksNS() >= until) return;
    }
}

void AudioOut::set_paused(bool paused) {
    const std::lock_guard device_lock(device_mutex_);
    if (paused == paused_) return;
    if (paused) fade_out(250);
    paused_ = paused;  // a replacement opens in the same state
    fed_at_ = pushed_at_ = std::chrono::steady_clock::now();
    feeds_seen_ = feeds_.load(std::memory_order_relaxed);
    if (!stream_ || (!paused && failed_.load(std::memory_order_acquire))) return;
    if (!paused) {
        if (const PlayingDevice::Format device = playing_on_.get(); device.known()) {
            const StreamLock stream_lock(stream_);
            if (!stream_lock) { mark_failed("cannot lock the audio stream"); return; }
            set_device_period(double(device.frames) * 1000.0 / double(device.rate));
        }
        if (failed_.load(std::memory_order_acquire)) return;
    }
    if (!(paused ? SDL_PauseAudioStreamDevice(stream_) : SDL_ResumeAudioStreamDevice(stream_))) {
        if (paused) mark_failed("cannot pause the device");
        else mark_failed("cannot resume the device");
    }
    if (!paused) return;

    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        mark_failed("cannot lock the audio stream");
        return;
    }
    // A resumed game starts with fresh samples, including the SDL buffer.
    queue_.clear();
    steering_.restart(target_ms_);
    transitions_.set_rate(rate_);
    applied_gain_ = gain_.load(std::memory_order_relaxed);
    gain_ramp_.jump(applied_gain_);
    discontinuity_ = false;
    if (!SDL_ClearAudioStream(stream_)) mark_failed("cannot clear audio on pause");
    if (!SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f)) mark_failed("cannot reset playback speed on pause");
}

// The queue's target and cap for a device period, without emptying it (device_mutex_ and the
// stream's lock held, or no stream).
void AudioOut::set_device_period(double period_ms) {
    device_period_ms_ = std::isfinite(period_ms) && period_ms > 0.0 ? period_ms : 0.0;
    apply_limits();
}
void AudioOut::apply_limits() {
    const AudioLimits limits = audio_limits(double(latency_ms_) + ahead_.extra_ms(), device_period_ms_);
    target_ms_ = limits.target_ms, cap_ms_ = limits.cap_ms;
    const size_t before = queue_.size();
    queue_.set_limits(frames_of(target_ms_, rate_), frames_of(cap_ms_, rate_));
    if (const size_t dropped = before - queue_.size()) {
        discontinuity_ = true;
        ++dropped_;
        dropped_us_ += uint64_t(dropped) * 1'000'000u / rate_;
        steering_.refill(target_ms_);
    }
}
void AudioOut::set_device_period_for_test(double period_ms) {
    const std::lock_guard device_lock(device_mutex_);
    if (!stream_) return set_device_period(period_ms);
    const StreamLock stream_lock(stream_);
    if (!stream_lock) {
        mark_failed("cannot lock the audio stream");
        return;
    }
    set_device_period(period_ms);
}

void AudioOut::stop_device_for_test() {
    const std::lock_guard device_lock(device_mutex_);
    if (stream_) (void)SDL_PauseAudioStreamDevice(stream_);
}

AudioOut::Stats AudioOut::take_stats() {
    const std::lock_guard device_lock(device_mutex_);
    const StreamLock stream_lock(stream_);
    Stats s;
    s.open_failures = std::exchange(open_failures_, 0);
    s.recoveries = std::exchange(recoveries_, 0);
    s.outage_ms = double(std::exchange(outage_us_, 0)) / 1000.0;
    s.pushes = std::exchange(pushes_, 0);
    const uint64_t sum = std::exchange(sum_us_, 0);
    s.average_ms = s.pushes ? double(sum) / double(s.pushes) / 1000.0 : 0;
    s.max_ms = std::exchange(max_us_, 0) / 1000.0;
    s.empty = empty_.exchange(0, std::memory_order_relaxed);
    s.dropped = std::exchange(dropped_, 0);
    s.callbacks = callbacks_.exchange(0, std::memory_order_relaxed);
    s.dropped_ms = double(std::exchange(dropped_us_, 0)) / 1000.0;
    s.ratio = steering_.ratio();
    return s;
}

}  // namespace qilin::host
