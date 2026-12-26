// The game's nn::audio imports, bound by symbol (docs/runtime-interfaces.md section 3). Each thunk moves the
// registers into the host-pointer API of nx::audio::api (client.h). The renderers' frames come from a FramePump run
// on a guest thread of ours, so each renderer's SystemEvent is signalled through the guest's own nn::os.
//
// The core links this as an object library (toad_audio_hle) and connects the output once:
//   nx::audio::hle::set_output([&](const int16_t* pcm, size_t frames, int channels, unsigned rate) {...});
#include "nx/audio/hle.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <nx/runtime.h>

#include "nx/audio/client.h"
#include "nx/audio/pump.h"
#include "nx/audio/renderer.h"
#include "nx/audio/thread_priority.h"
#include "nx/audio/wav.h"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/game_priority.hpp"
#include "qilin/rt/options.hpp"

namespace nx::audio::hle {

namespace {

using namespace nx::audio::api;

template <class T>
T* p(uint64_t a) {
    return reinterpret_cast<T*>(static_cast<uintptr_t>(a));
}
float f(const CPU& c, int n) { return c.v[n].f32[0]; }
void ret(CPU& c, uint64_t v) { c.x[0] = v; }
void ret_bool(CPU& c, bool v) { c.x[0] = v ? 1 : 0; }
// nn::audio::AudioRendererHandle is 16 bytes in this SDK, passed by value in two registers (x0 and x1, the first is
// ours): the arguments after it start at x2.
AudioRendererHandle handle(uint64_t v) { return AudioRendererHandle{{p<void>(v)}}; }

// A guest function on this thread, the caller's registers kept.
uint64_t guest_at(CPU& c, uint64_t target, std::initializer_list<uint64_t> args) {
    uint64_t saved[31];
    std::memcpy(saved, c.x, sizeof saved);
    int k = 0;
    for (uint64_t a : args) c.x[k++] = a;
    nx::call(c, target);
    const uint64_t result = c.x[0];
    std::memcpy(c.x, saved, sizeof saved);
    return result;
}
uint64_t guest_function(const char* symbol) {
    const uint64_t target = nx::find_symbol(symbol);
    if (!target) nx::fatal("audio: %s not found", symbol);
    return target;
}
uint64_t guest(CPU& c, const char* symbol, std::initializer_list<uint64_t> args) {
    return guest_at(c, guest_function(symbol), args);
}

constexpr const char* kCreateSystemEvent = "_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb";
constexpr const char* kSignalSystemEvent = "_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE";
constexpr const char* kCreateThread = "_ZN2nn2os12CreateThreadEPNS0_10ThreadTypeEPFvPvES3_S3_mi";
constexpr const char* kStartThread = "_ZN2nn2os11StartThreadEPNS0_10ThreadTypeE";
constexpr const char* kPumpEntry = "__toad_audio_pump";
constexpr uint64_t kEventClearAuto = 1;
constexpr uint64_t kPumpStack = 0x10000, kPumpThreadObject = 0x1000;
constexpr uint64_t kGuestFrameNs = 5'000'000;  // a renderer frame: 240 samples at 48 kHz
constexpr uint64_t kPumpPriority = 16;  // high, as the console's audio threads

std::mutex g_lock;
std::map<Renderer*, uint64_t> g_events;  // renderer -> the game's SystemEventType
std::shared_ptr<const FramePump::Output> g_output;  // (shared: taken each frame without copying the function)
thread_local CPU* t_cpu = nullptr;  // the pump thread's context, for the event signals

// TOAD_AUDIO_CAPTURE=<file.wav>: the final mix as the pump hands it to the output, every frame, also when no device
// plays it (a headless replay). Opened at the first frame (its rate and channels), closed at exit.
// The file is written by a thread of its own (WavRecorder): from the pump's, a slow disk held the sound up by a third of
// a second and more, spoiling what the capture is there to measure.
std::mutex g_capture_lock;
WavRecorder g_capture([](const char* line) { nx::log("audio: %s", line); });
std::filesystem::path g_capture_path;
bool g_capture_tried = false;
unsigned g_capture_rate = 0;
int g_capture_channels = 0;
std::atomic<bool> g_paced{false};  // a replay may run faster than time: the capture waits for the disk, nothing left out

void capture(const int16_t* pcm, size_t frames, int channels, unsigned rate) {
    std::lock_guard lk(g_capture_lock);
    if (!g_capture_tried) {
        g_capture_tried = true;
        auto path = g_capture_path.empty() ? qilin::rt::environment_path("TOAD_AUDIO_CAPTURE") : g_capture_path;
        if (!path.empty()) {
            g_capture_rate = rate, g_capture_channels = channels;
            if (!g_capture.start(std::move(path), rate, channels)) nx::log("audio: TOAD_AUDIO_CAPTURE: couldn't be started");
        }
    }
    if (!g_capture.running()) return;
    if (g_capture_rate == rate && g_capture_channels == channels) {
        g_capture.push(pcm, frames, g_paced.load(std::memory_order_relaxed));
    } else {
        nx::log("audio: TOAD_AUDIO_CAPTURE stopped: the output is now %u Hz, %d channels (the file's: %u Hz, %d)",
                rate, channels, g_capture_rate, g_capture_channels);
        g_capture.finish();
    }
}

// TOAD_AUDIO_TRACE=1: the voices' setup and wave buffers in the log ("audio trace:"), up to kTraceLines lines,
// each with the pump's frame count, to see what the game queues and when.
constexpr int kTraceLines = 4000;
std::atomic<uint64_t> g_frames{0};
std::atomic<int>& trace_left() {
    static std::atomic<int> left{qilin::rt::env_switch("TOAD_AUDIO_TRACE") ? kTraceLines : 0};
    return left;
}

bool tracing() {
    auto& remaining = trace_left();
    int left = remaining.load(std::memory_order_relaxed);
    while (left > 0) {
        if (remaining.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) return true;
    }
    return false;
}
unsigned long long frames_now() { return static_cast<unsigned long long>(g_frames.load(std::memory_order_relaxed)); }

FramePump& pump();

// Once a second of frames: what the mixer did and cost (the log's "audio:" lines).
void log_stats(FramePump::Stats& total, uint64_t& logged) {
    const FramePump::Stats s = pump().take_stats();
    if (!s.frames) return;
    total.frames += s.frames;
    total.render_us += s.render_us;
    total.render_us_max = std::max(total.render_us_max, s.render_us_max);
    total.aux_underruns += s.aux_underruns;
    total.late_updates += s.late_updates;
    total.hurried += s.hurried;
    total.stalled += s.stalled;
    total.starved += s.starved;
    total.resyncs += s.resyncs;
    total.late_us_max = std::max(total.late_us_max, s.late_us_max);
    total.cut += s.cut;
    total.cut_most = std::max(total.cut_most, s.cut_most);
    const double frame_us = 5000.0;  // 240 samples at 48 kHz, the game's frame
    const double avg = s.render_us / double(s.frames);
    const double peak_db = s.peak > 0 ? 20.0 * std::log10(double(s.peak) / 32768.0) : -999.0;
    nx::log("audio: %llu frames: render avg %.0f us max %.0f us (%.1f%% of a frame), voices/frame %.1f, peak %.1f dBFS, "
            "aux underruns %llu, buffers %llu, starved voices %llu; paced %llu stalled %llu late updates %llu; "
            "late by %.0f us at most, resyncs %llu, hurried %llu",
            static_cast<unsigned long long>(s.frames), avg, s.render_us_max, 100.0 * avg / frame_us,
            double(s.voices) / double(s.frames), peak_db, static_cast<unsigned long long>(s.aux_underruns),
            static_cast<unsigned long long>(s.buffers), static_cast<unsigned long long>(s.starved),
            static_cast<unsigned long long>(s.paced),
            static_cast<unsigned long long>(s.stalled), static_cast<unsigned long long>(s.late_updates), s.late_us_max,
            static_cast<unsigned long long>(s.resyncs), static_cast<unsigned long long>(s.hurried));
    if (++logged % 10 == 0)
        nx::log("audio: so far %llu frames (%.1f s): render avg %.0f us max %.0f us, aux underruns %llu, starved voices "
                "%llu, stalled %llu, late updates %llu, late by %.0f us at most, resyncs %llu, voices faded out in mid-wave "
                "%llu (from %.0f at most)",
                static_cast<unsigned long long>(total.frames), double(total.frames) * frame_us / 1e6,
                total.render_us / double(total.frames), total.render_us_max,
                static_cast<unsigned long long>(total.aux_underruns), static_cast<unsigned long long>(total.starved),
                static_cast<unsigned long long>(total.stalled),
                static_cast<unsigned long long>(total.late_updates), total.late_us_max,
                static_cast<unsigned long long>(total.resyncs), static_cast<unsigned long long>(total.cut),
                double(total.cut_most));
}

FramePump& pump() {
    static FramePump instance(
        [](const int16_t* pcm, size_t frames, int channels, unsigned rate) {
            std::shared_ptr<const FramePump::Output> out;
            {
                std::lock_guard lk(g_lock);
                out = g_output;
            }
            g_frames.fetch_add(1, std::memory_order_relaxed);
            capture(pcm, frames, channels, rate);
            if (out && *out) (*out)(pcm, frames, channels, rate);
        },
        [](Renderer& r) {
            uint64_t event = 0;
            {
                std::lock_guard lk(g_lock);
                if (auto it = g_events.find(&r); it != g_events.end()) event = it->second;
            }
            if (!event || !t_cpu) return;
            static const uint64_t signal = guest_function(kSignalSystemEvent);  // (200 times a second)
            guest_at(*t_cpu, signal, {event});
        });
    static const bool attached = (instance.attach(), true);
    (void)attached;
    return instance;
}

// The "audio:" lines are made by a thread of their own (gathering the stats and formatting them is no work for the
// pump's thread). Its lock and condition variable are never destroyed: the thread is detached and waits on them to the
// end, and a way out that ran static destructors (exit() on iOS) would destroy them under its wait.
struct StatsWake {
    std::mutex lock;
    std::condition_variable cv;
};
StatsWake& stats_wake() {
    static StatsWake* w = new StatsWake;
    return *w;
}
std::atomic<uint64_t> g_stats_due{0};  // seconds of frames rendered (200 frames each)

void stats_thread() {
    FramePump::Stats total;
    uint64_t logged = 0, done = 0;
    StatsWake& wake = stats_wake();
    for (;;) {
        {
            std::unique_lock lk(wake.lock);
            wake.cv.wait_for(lk, std::chrono::seconds(1),
                             [&] { return g_stats_due.load(std::memory_order_relaxed) != done; });
        }
        const uint64_t due = g_stats_due.load(std::memory_order_relaxed);
        if (due == done) continue;
        done = due;
        log_stats(total, logged);
    }
}

std::atomic<bool> g_guest_timed{false};

void pump_thread(CPU& c) {
    t_cpu = &c;
    const char* raised = raise_audio_thread();
    StatsWake& stats = stats_wake();  // (made before the thread that waits on it)
    try {
        std::thread(stats_thread).detach();
    } catch (const std::system_error& e) {  // (only the log's figures are lost)
        nx::log("audio: no thread for the statistics: %s", e.what());
    }
    nx::log("audio: frame pump running (thread priority: %s)", raised ? raised : "the host's default, raising refused");
    const bool guest_timed = g_guest_timed.load();
    for (uint64_t n = 1;; n++) {
        if (guest_timed) {
            const uint64_t saved = c.x[0];
            c.x[0] = kGuestFrameNs;
            nx::svc(c, 0x0B, 0);  // svcSleepThread
            c.x[0] = saved;
        }
        pump().tick(!guest_timed);
        if (n % 200 == 0) {
            g_stats_due.fetch_add(1, std::memory_order_relaxed);
            stats.cv.notify_one();
        }
    }
}

void start_pump(CPU& c) {
    static std::once_flag once;
    std::call_once(once, [&] {
        const uint64_t thread = nx::kernel_alloc(kPumpThreadObject), stack = nx::kernel_alloc(kPumpStack);
        const uint64_t rc =
            guest(c, kCreateThread, {thread, nx::hle_address(kPumpEntry), 0, stack, kPumpStack, kPumpPriority});
        if (rc) {
            nx::log("audio: CreateThread failed (%llx): no audio frames", static_cast<unsigned long long>(rc));
            return;
        }
        guest(c, kStartThread, {thread});
    });
}

// ---- renderer ----
void hInitializeAudioRendererParameter(CPU& c) { InitializeAudioRendererParameter(p<AudioRendererParameter>(c.x[0])); }
void hIsValidAudioRendererParameter(CPU& c) { ret_bool(c, IsValidAudioRendererParameter(*p<AudioRendererParameter>(c.x[0]))); }
void hGetAudioRendererWorkBufferSize(CPU& c) { ret(c, GetAudioRendererWorkBufferSize(*p<AudioRendererParameter>(c.x[0]))); }
void hGetAudioRendererConfigWorkBufferSize(CPU& c) { ret(c, GetAudioRendererConfigWorkBufferSize(*p<AudioRendererParameter>(c.x[0]))); }
void hGetRequiredBufferSizeForPerformanceFrames(CPU& c) { ret(c, GetRequiredBufferSizeForPerformanceFrames(*p<AudioRendererParameter>(c.x[0]))); }
void hOpenAudioRenderer(CPU& c) {  // (AudioRendererHandle*, os::SystemEvent*, const AudioRendererParameter&, void*, size_t)
    pump();
    auto* h = p<AudioRendererHandle>(c.x[0]);
    const uint64_t event = c.x[1];
    const Result rc = OpenAudioRenderer(h, *p<AudioRendererParameter>(c.x[2]), p<void>(c.x[3]), c.x[4]);
    if (rc == 0) {
        guest(c, kCreateSystemEvent, {event, kEventClearAuto, 0});
        {
            std::lock_guard lk(g_lock);
            g_events[renderer_of(*h)] = event;
        }
        start_pump(c);
    }
    ret(c, rc);
}
void hCloseAudioRenderer(CPU& c) {
    {
        std::lock_guard lk(g_lock);
        g_events.erase(renderer_of(handle(c.x[0])));
    }
    CloseAudioRenderer(handle(c.x[0]));
}
void hStartAudioRenderer(CPU& c) { ret(c, StartAudioRenderer(handle(c.x[0]))); }
void hStopAudioRenderer(CPU& c) { StopAudioRenderer(handle(c.x[0])); }
void hExecuteAudioRendererRendering(CPU& c) { ret(c, ExecuteAudioRendererRendering(handle(c.x[0]))); }
void hSetAudioRendererRenderingTimeLimit(CPU& c) { ret(c, SetAudioRendererRenderingTimeLimit(handle(c.x[0]), int(c.x[2]))); }
void hGetAudioRendererRenderingTimeLimit(CPU& c) { ret(c, uint64_t(uint32_t(GetAudioRendererRenderingTimeLimit(handle(c.x[0]))))); }
void hInitializeAudioRendererConfig(CPU& c) {
    ret(c, InitializeAudioRendererConfig(p<AudioRendererConfig>(c.x[0]), *p<AudioRendererParameter>(c.x[1]), p<void>(c.x[2]), c.x[3]));
}
// (Each few milliseconds, from the thread of the game's that makes its sound.)
void hRequestUpdateAudioRenderer(CPU& c) {
    qilin::rt::sound_needs_this_thread();
    ret(c, RequestUpdateAudioRenderer(handle(c.x[0]), p<AudioRendererConfig>(c.x[2])));
}
void hSetPerformanceFrameBuffer(CPU& c) { ret(c, SetPerformanceFrameBuffer(p<AudioRendererConfig>(c.x[0]), p<void>(c.x[1]), c.x[2])); }

// ---- memory pools ----
void hAcquireMemoryPool(CPU& c) { ret_bool(c, AcquireMemoryPool(p<AudioRendererConfig>(c.x[0]), p<MemoryPoolType>(c.x[1]), p<void>(c.x[2]), c.x[3])); }
void hReleaseMemoryPool(CPU& c) { ReleaseMemoryPool(p<AudioRendererConfig>(c.x[0]), p<MemoryPoolType>(c.x[1])); }
void hRequestAttachMemoryPool(CPU& c) { ret_bool(c, RequestAttachMemoryPool(p<MemoryPoolType>(c.x[0]))); }
void hRequestDetachMemoryPool(CPU& c) { ret_bool(c, RequestDetachMemoryPool(p<MemoryPoolType>(c.x[0]))); }
// A game polls this after a RequestAttach (sead's effects spin on it): the attach comes with the sound thread's next
// update, so the pump is hurried (FramePump::hurry_pulse) while it polls one not yet there.
// When a replay's threads take turns (set_guest_timed), each pending poll also sleeps 1 ms of the guest's time, so the
// others run and the guest's clock moves on to the pump's next frame.
void yield_turn(CPU& c) {
    if (!g_guest_timed.load(std::memory_order_relaxed)) return;
    const uint64_t saved = c.x[0];
    c.x[0] = 1'000'000;
    nx::svc(c, 0x0B, 0);  // svcSleepThread
    c.x[0] = saved;
}
bool pending(const MemoryPoolType* pool) {
    const MemoryPoolState state = GetMemoryPoolState(pool);
    return state == MemoryPoolState_RequestAttach || state == MemoryPoolState_RequestDetach;
}
void hIsMemoryPoolAttached(CPU& c) {  // (polled for an attach, and for a detach)
    const auto* pool = p<MemoryPoolType>(c.x[0]);
    const bool attached = IsMemoryPoolAttached(pool);
    if (pending(pool)) {
        pump().hurry_pulse();
        yield_turn(c);
    }
    ret_bool(c, attached);
}

// nn::os::ReceiveMessageQueue: the SDK's own, run as it is, hurrying the pump while it waits when called from nn::atk's
// CommandManager::WaitCommandReply: a game thread waiting for the sound thread to answer a command (atk's effects
// clear that way, one round trip each: 5-15 ms of a frame on a scene change without the hurry).
constexpr const char* kReceiveMessageQueue = "_ZN2nn2os19ReceiveMessageQueueEPmPNS0_16MessageQueueTypeE";
constexpr const char* kWaitCommandReply = "_ZN2nn3atk6detail14CommandManager16WaitCommandReplyEj";

// [start, end) of the guest function `name` defines; {0, 0} when no module has it.
std::pair<uint64_t, uint64_t> function_range(const char* name) {
    const uint64_t a = nx::find_symbol(name);
    const nx::LoadedModule* m = a ? nx::module_at(a) : nullptr;
    if (!m) return {0, 0};
    for (size_t k = 0; k < m->info->symbol_count; k++) {
        const nx::Symbol& sym = m->info->symbols[k];
        if (m->info->base + sym.value == a && std::strcmp(sym.name, name) == 0) return {a, a + sym.size};
    }
    return {0, 0};
}

void hReceiveMessageQueue(CPU& c) {
    static const uint64_t real = nx::find_symbol(kReceiveMessageQueue);
    static const std::pair<uint64_t, uint64_t> waiter = function_range(kWaitCommandReply);
    if (!real) nx::fatal("audio: %s not found", kReceiveMessageQueue);
    const uint64_t from = c.x[30];
    struct Hurry {  // (ended however the call ends)
        bool on;
        explicit Hurry(bool h) : on(h) {
            if (on) pump().hurry_begin();
        }
        ~Hurry() {
            if (on) pump().hurry_end();
        }
        Hurry(const Hurry&) = delete;
        Hurry& operator=(const Hurry&) = delete;
    } hurry(from >= waiter.first && from < waiter.second);
    nx::call(c, real);
}
void hGetMemoryPoolState(CPU& c) {
    const auto* pool = p<MemoryPoolType>(c.x[0]);
    const MemoryPoolState state = GetMemoryPoolState(pool);
    if (pending(pool)) {  // (asked in a loop as IsMemoryPoolAttached is: it waited out the pump's whole period)
        pump().hurry_pulse();
        yield_turn(c);
    }
    ret(c, uint64_t(uint32_t(state)));
}

// ---- mixes ----
void hAcquireFinalMix(CPU& c) { ret_bool(c, AcquireFinalMix(p<AudioRendererConfig>(c.x[0]), p<FinalMixType>(c.x[1]), int(c.x[2]))); }
void hReleaseFinalMix(CPU& c) { ReleaseFinalMix(p<AudioRendererConfig>(c.x[0]), p<FinalMixType>(c.x[1])); }
void hAcquireSubMix(CPU& c) { ret_bool(c, AcquireSubMix(p<AudioRendererConfig>(c.x[0]), p<SubMixType>(c.x[1]), int(c.x[2]), int(c.x[3]))); }
void hReleaseSubMix(CPU& c) { ReleaseSubMix(p<AudioRendererConfig>(c.x[0]), p<SubMixType>(c.x[1])); }
void hSetSubMixDestinationFinal(CPU& c) { SetSubMixDestination(p<AudioRendererConfig>(c.x[0]), p<SubMixType>(c.x[1]), p<FinalMixType>(c.x[2])); }
void hSetSubMixDestinationSub(CPU& c) { SetSubMixDestination(p<AudioRendererConfig>(c.x[0]), p<SubMixType>(c.x[1]), p<SubMixType>(c.x[2])); }
void hSetSubMixMixVolumeFinal(CPU& c) { SetSubMixMixVolume(p<SubMixType>(c.x[0]), p<FinalMixType>(c.x[1]), f(c, 0), int(c.x[2]), int(c.x[3])); }
void hSetSubMixMixVolumeSub(CPU& c) { SetSubMixMixVolume(p<SubMixType>(c.x[0]), p<SubMixType>(c.x[1]), f(c, 0), int(c.x[2]), int(c.x[3])); }
void hSetSubMixVolume(CPU& c) { SetSubMixVolume(p<SubMixType>(c.x[0]), f(c, 0)); }
void hGetSubMixNodeId(CPU& c) { ret(c, GetSubMixNodeId(p<SubMixType>(c.x[0]))); }

// ---- voices ----
void hAcquireVoiceSlot(CPU& c) {  // (config, voice, int rate, int channels, SampleFormat, int priority, const void*, size_t)
    const bool ok = AcquireVoiceSlot(p<AudioRendererConfig>(c.x[0]), p<VoiceType>(c.x[1]), int(c.x[2]), int(c.x[3]),
                                     int(c.x[4]), int(c.x[5]), p<const void>(c.x[6]), c.x[7]);
    if (tracing())
        nx::log("audio trace: f=%llu acquire voice %llx rate %d channels %d format %d priority %d extra %llx/%llu -> %d",
                frames_now(), static_cast<unsigned long long>(c.x[1]), int(c.x[2]), int(c.x[3]), int(c.x[4]), int(c.x[5]),
                static_cast<unsigned long long>(c.x[6]), static_cast<unsigned long long>(c.x[7]), ok ? 1 : 0);
    ret_bool(c, ok);
}
void hReleaseVoiceSlot(CPU& c) { ReleaseVoiceSlot(p<AudioRendererConfig>(c.x[0]), p<VoiceType>(c.x[1])); }
void hIsVoiceValid(CPU& c) { ret_bool(c, IsVoiceValid(p<VoiceType>(c.x[0]))); }
void hAppendWaveBuffer(CPU& c) {
    const auto* b = p<const WaveBuffer>(c.x[1]);
    const bool ok = AppendWaveBuffer(p<VoiceType>(c.x[0]), b);
    // A full queue: the game tries the same buffer again each frame; the trace shows the first try only.
    static thread_local std::map<uint64_t, uint64_t> refused;  // voice -> the buffer last refused
    bool again = false;
    const bool watching = b && trace_left().load(std::memory_order_relaxed) != 0;
    if (watching && !ok) {
        auto [it, fresh] = refused.try_emplace(c.x[0], b->buffer);
        again = !fresh && it->second == b->buffer;
        it->second = b->buffer;
    } else if (watching) {
        refused.erase(c.x[0]);
    }
    if (b && !again && tracing()) {
        int16_t ctx[3] = {};
        if (b->context && b->context_size >= sizeof ctx) std::memcpy(ctx, p<const void>(b->context), sizeof ctx);
        nx::log("audio trace: f=%llu append voice %llx buffer %llx size %llu samples %d..%d loop %d eos %d context "
                "%llx/%llu (%04x %d %d) -> %d",
                frames_now(), static_cast<unsigned long long>(c.x[0]), static_cast<unsigned long long>(b->buffer),
                static_cast<unsigned long long>(b->size), b->start_sample_offset, b->end_sample_offset, b->loop ? 1 : 0,
                b->is_end_of_stream ? 1 : 0, static_cast<unsigned long long>(b->context),
                static_cast<unsigned long long>(b->context_size), uint16_t(ctx[0]), ctx[1], ctx[2], ok ? 1 : 0);
    }
    ret_bool(c, ok);
}
void hGetReleasedWaveBuffer(CPU& c) {
    const WaveBuffer* b = GetReleasedWaveBuffer(p<VoiceType>(c.x[0]));
    if (b && tracing())
        nx::log("audio trace: f=%llu released voice %llx buffer %llx", frames_now(), static_cast<unsigned long long>(c.x[0]),
                static_cast<unsigned long long>(b->buffer));
    ret(c, reinterpret_cast<uintptr_t>(b));
}
void hSetVoiceDestinationFinal(CPU& c) { SetVoiceDestination(p<AudioRendererConfig>(c.x[0]), p<VoiceType>(c.x[1]), p<FinalMixType>(c.x[2])); }
void hSetVoiceDestinationSub(CPU& c) { SetVoiceDestination(p<AudioRendererConfig>(c.x[0]), p<VoiceType>(c.x[1]), p<SubMixType>(c.x[2])); }
void hSetVoiceMixVolumeFinal(CPU& c) { SetVoiceMixVolume(p<VoiceType>(c.x[0]), p<FinalMixType>(c.x[1]), f(c, 0), int(c.x[2]), int(c.x[3])); }
void hSetVoiceMixVolumeSub(CPU& c) { SetVoiceMixVolume(p<VoiceType>(c.x[0]), p<SubMixType>(c.x[1]), f(c, 0), int(c.x[2]), int(c.x[3])); }
void hSetVoiceVolume(CPU& c) { SetVoiceVolume(p<VoiceType>(c.x[0]), f(c, 0)); }
void hSetVoicePitch(CPU& c) {
    static thread_local std::map<uint64_t, float> last;  // the trace: changes only
    if (trace_left().load(std::memory_order_relaxed) != 0) {
        auto [it, fresh] = last.try_emplace(c.x[0], f(c, 0));
        if ((fresh || std::fabs(it->second - f(c, 0)) > 1e-4f) && tracing())
            nx::log("audio trace: f=%llu pitch voice %llx %.6f", frames_now(), static_cast<unsigned long long>(c.x[0]),
                    double(f(c, 0)));
        it->second = f(c, 0);
    }
    SetVoicePitch(p<VoiceType>(c.x[0]), f(c, 0));
}
void hSetVoicePriority(CPU& c) { SetVoicePriority(p<VoiceType>(c.x[0]), int(c.x[1])); }
void hSetVoicePlayState(CPU& c) {
    if (tracing())
        nx::log("audio trace: f=%llu play voice %llx state %d", frames_now(), static_cast<unsigned long long>(c.x[0]),
                int(int32_t(c.x[1])));
    SetVoicePlayState(p<VoiceType>(c.x[0]), PlayState(int32_t(c.x[1])));
}
void hGetVoicePlayState(CPU& c) { ret(c, uint64_t(uint32_t(GetVoicePlayState(p<VoiceType>(c.x[0]))))); }
void hSetVoiceBiquadFilterParameter(CPU& c) {
    SetVoiceBiquadFilterParameter(p<VoiceType>(c.x[0]), int(c.x[1]), *p<BiquadFilterParameter>(c.x[2]));
}
void hGetVoicePlayedSampleCount(CPU& c) { ret(c, uint64_t(GetVoicePlayedSampleCount(p<VoiceType>(c.x[0])))); }
void hIsVoiceDroppedFlagOn(CPU& c) { ret_bool(c, IsVoiceDroppedFlagOn(p<VoiceType>(c.x[0]))); }
void hGetVoiceNodeId(CPU& c) { ret(c, GetVoiceNodeId(p<VoiceType>(c.x[0]))); }

// An effect is removable once the renderer has left it, with its next update; nn::atk's effects spin on the question (with
// no wait at all, each holding its lock as it asks) when a scene ends. Not yet: the pump is hurried, and in a replay whose
// threads take turns the others get theirs (else it was asked for 30 s, until the watch let it run loose).
void ret_removable(CPU& c, bool removable) {
    if (!removable) {
        pump().hurry_pulse();
        yield_turn(c);
    }
    ret_bool(c, removable);
}

// ---- aux ----
void hGetRequiredBufferSizeForAuxSendReturnBuffer(CPU& c) {
    ret(c, GetRequiredBufferSizeForAuxSendReturnBuffer(p<AudioRendererParameter>(c.x[0]), int(c.x[1]), int(c.x[2])));
}
void hAddAuxFinal(CPU& c) {
    ret(c, AddAux(p<AudioRendererConfig>(c.x[0]), p<AuxType>(c.x[1]), p<FinalMixType>(c.x[2]), p<void>(c.x[3]), p<void>(c.x[4]), c.x[5]));
}
void hAddAuxSub(CPU& c) {
    ret(c, AddAux(p<AudioRendererConfig>(c.x[0]), p<AuxType>(c.x[1]), p<SubMixType>(c.x[2]), p<void>(c.x[3]), p<void>(c.x[4]), c.x[5]));
}
void hRemoveAuxFinal(CPU& c) { RemoveAux(p<AudioRendererConfig>(c.x[0]), p<AuxType>(c.x[1]), p<FinalMixType>(c.x[2])); }
void hRemoveAuxSub(CPU& c) { RemoveAux(p<AudioRendererConfig>(c.x[0]), p<AuxType>(c.x[1]), p<SubMixType>(c.x[2])); }
void hIsAuxRemovable(CPU& c) { ret_removable(c, IsAuxRemovable(p<AuxType>(c.x[0]))); }
void hSetAuxEnabled(CPU& c) { SetAuxEnabled(p<AuxType>(c.x[0]), (c.x[1] & 0xFF) != 0); }
void hSetAuxInputOutput(CPU& c) { SetAuxInputOutput(p<AuxType>(c.x[0]), p<const int8_t>(c.x[1]), p<const int8_t>(c.x[2]), int(c.x[3])); }
void hGetAuxSampleCount(CPU& c) { ret(c, uint64_t(uint32_t(GetAuxSampleCount(p<AuxType>(c.x[0]))))); }
void hGetAuxSampleRate(CPU& c) { ret(c, uint64_t(uint32_t(GetAuxSampleRate(p<AuxType>(c.x[0]))))); }
void hReadAuxSendBuffer(CPU& c) { ret(c, uint64_t(uint32_t(ReadAuxSendBuffer(p<AuxType>(c.x[0]), p<int32_t>(c.x[1]), int(c.x[2]))))); }
void hWriteAuxReturnBuffer(CPU& c) {
    ret(c, uint64_t(uint32_t(WriteAuxReturnBuffer(p<AuxType>(c.x[0]), p<const int32_t>(c.x[1]), int(c.x[2])))));
}

// ---- sinks ----
void hAddDeviceSink(CPU& c) {
    ret(c, AddDeviceSink(p<AudioRendererConfig>(c.x[0]), p<DeviceSinkType>(c.x[1]), p<FinalMixType>(c.x[2]), p<const int8_t>(c.x[3]),
                         int(c.x[4]), p<const char>(c.x[5])));
}
void hSetDownMixParameter(CPU& c) { SetDownMixParameter(p<DeviceSinkType>(c.x[0]), p<const DownMixParameter>(c.x[1])); }
void hSetDownMixParameterEnabled(CPU& c) { SetDownMixParameterEnabled(p<DeviceSinkType>(c.x[0]), (c.x[1] & 0xFF) != 0); }
void hGetSinkNodeIdDevice(CPU& c) { ret(c, GetSinkNodeId(p<DeviceSinkType>(c.x[0]))); }
void hGetSinkNodeIdCircular(CPU& c) { ret(c, GetSinkNodeId(p<CircularBufferSinkType>(c.x[0]))); }
void hGetRequiredBufferSizeForCircularBufferSink(CPU& c) {
    ret(c, GetRequiredBufferSizeForCircularBufferSink(p<AudioRendererParameter>(c.x[0]), int(c.x[1]), int(c.x[2]), int(c.x[3])));
}
void hAddCircularBufferSink(CPU& c) {
    ret(c, AddCircularBufferSink(p<AudioRendererConfig>(c.x[0]), p<CircularBufferSinkType>(c.x[1]), p<FinalMixType>(c.x[2]),
                                 p<const int8_t>(c.x[3]), int(c.x[4]), p<void>(c.x[5]), c.x[6], int(c.x[7])));
}
void hRemoveCircularBufferSink(CPU& c) {
    RemoveCircularBufferSink(p<AudioRendererConfig>(c.x[0]), p<CircularBufferSinkType>(c.x[1]), p<FinalMixType>(c.x[2]));
}
void hReadCircularBufferSink(CPU& c) { ret(c, ReadCircularBufferSink(p<CircularBufferSinkType>(c.x[0]), p<void>(c.x[1]), c.x[2])); }

// ---- device ----
void hAcquireAudioDeviceNotificationForOutput(CPU& c) {  // an event that is never signalled: the output never changes
    guest(c, kCreateSystemEvent, {c.x[0], kEventClearAuto, 0});
}
void hListAudioDeviceName(CPU& c) { ret(c, uint64_t(uint32_t(ListAudioDeviceName(p<AudioDeviceName>(c.x[0]), int(c.x[1]))))); }
void hSetAudioDeviceOutputVolume(CPU& c) { SetAudioDeviceOutputVolume(p<const AudioDeviceName>(c.x[0]), f(c, 0)); }
void hGetActiveAudioDeviceChannelCountForOutput(CPU& c) { ret(c, uint64_t(uint32_t(GetActiveAudioDeviceChannelCountForOutput()))); }

// ---- PerformanceInfo ----
void hPerformanceInfoCtor(CPU& c) { PerformanceInfo_Construct(p<PerformanceInfo>(c.x[0])); }
void hPerformanceInfoDtor(CPU& c) { PerformanceInfo_Destruct(p<PerformanceInfo>(c.x[0])); }
void hPerformanceInfoSetBuffer(CPU& c) { ret_bool(c, PerformanceInfo_SetBuffer(p<PerformanceInfo>(c.x[0]), p<const void>(c.x[1]), c.x[2])); }
void hPerformanceInfoMoveToNextFrame(CPU& c) { ret_bool(c, PerformanceInfo_MoveToNextFrame(p<PerformanceInfo>(c.x[0]))); }
void hPerformanceInfoGetEntries(CPU& c) {
    ret(c, reinterpret_cast<uintptr_t>(PerformanceInfo_GetEntries(p<const PerformanceInfo>(c.x[0]), p<int>(c.x[1]))));
}
void hPerformanceInfoGetTotalProcessingTime(CPU& c) {
    ret(c, uint64_t(uint32_t(PerformanceInfo_GetTotalProcessingTime(p<const PerformanceInfo>(c.x[0])))));
}

}  // namespace

void set_capture_path(std::filesystem::path path) { g_capture_path = std::move(path); }

void finish_capture() {
    std::lock_guard lk(g_capture_lock);
    g_capture_tried = true;
    g_capture.finish();  // (it says itself what went wrong)
}

void set_output(FramePump::Output output) {
    auto next = std::make_shared<const FramePump::Output>(std::move(output));
    std::lock_guard lk(g_lock);
    g_output.swap(next);
}

void set_pace(FramePump::Pace pace) {
    g_paced.store(pace != nullptr || g_guest_timed.load());
    pump().set_pace(std::move(pace));
}
void set_guest_timed(bool on) {
    g_guest_timed.store(on);
    if (on) g_paced.store(true);
}

void set_lead(std::chrono::milliseconds lead) { pump().set_lead(lead); }
void set_paused(bool paused) { pump().set_paused(paused); }
void set_speed(double speed) { pump().set_speed(speed); }

// The 80 imports, by their mangled names in main's import table.
NX_HLE("__toad_audio_pump", pump_thread);
NX_HLE("_ZN2nn5audio32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE", hInitializeAudioRendererParameter);
NX_HLE("_ZN2nn5audio29IsValidAudioRendererParameterERKNS0_22AudioRendererParameterE", hIsValidAudioRendererParameter);
NX_HLE("_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE", hGetAudioRendererWorkBufferSize);
NX_HLE("_ZN2nn5audio36GetAudioRendererConfigWorkBufferSizeERKNS0_22AudioRendererParameterE", hGetAudioRendererConfigWorkBufferSize);
NX_HLE("_ZN2nn5audio41GetRequiredBufferSizeForPerformanceFramesERKNS0_22AudioRendererParameterE", hGetRequiredBufferSizeForPerformanceFrames);
NX_HLE("_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm", hOpenAudioRenderer);
NX_HLE("_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE", hCloseAudioRenderer);
NX_HLE("_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE", hStartAudioRenderer);
NX_HLE("_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE", hStopAudioRenderer);
NX_HLE("_ZN2nn5audio29ExecuteAudioRendererRenderingENS0_19AudioRendererHandleE", hExecuteAudioRendererRendering);
NX_HLE("_ZN2nn5audio34SetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleEi", hSetAudioRendererRenderingTimeLimit);
NX_HLE("_ZN2nn5audio34GetAudioRendererRenderingTimeLimitENS0_19AudioRendererHandleE", hGetAudioRendererRenderingTimeLimit);
NX_HLE("_ZN2nn5audio29InitializeAudioRendererConfigEPNS0_19AudioRendererConfigERKNS0_22AudioRendererParameterEPvm", hInitializeAudioRendererConfig);
NX_HLE("_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE", hRequestUpdateAudioRenderer);
NX_HLE("_ZN2nn5audio25SetPerformanceFrameBufferEPNS0_19AudioRendererConfigEPvm", hSetPerformanceFrameBuffer);
NX_HLE("_ZN2nn5audio17AcquireMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeEPvm", hAcquireMemoryPool);
NX_HLE("_ZN2nn5audio17ReleaseMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeE", hReleaseMemoryPool);
NX_HLE("_ZN2nn5audio23RequestAttachMemoryPoolEPNS0_14MemoryPoolTypeE", hRequestAttachMemoryPool);
NX_HLE("_ZN2nn5audio23RequestDetachMemoryPoolEPNS0_14MemoryPoolTypeE", hRequestDetachMemoryPool);
NX_HLE("_ZN2nn5audio20IsMemoryPoolAttachedEPKNS0_14MemoryPoolTypeE", hIsMemoryPoolAttached);
NX_HLE("_ZN2nn5audio18GetMemoryPoolStateEPKNS0_14MemoryPoolTypeE", hGetMemoryPoolState);
NX_HLE(kReceiveMessageQueue, hReceiveMessageQueue);
NX_HLE("_ZN2nn5audio15AcquireFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeEi", hAcquireFinalMix);
NX_HLE("_ZN2nn5audio15ReleaseFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeE", hReleaseFinalMix);
NX_HLE("_ZN2nn5audio13AcquireSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEii", hAcquireSubMix);
NX_HLE("_ZN2nn5audio13ReleaseSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeE", hReleaseSubMix);
NX_HLE("_ZN2nn5audio20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEPNS0_12FinalMixTypeE", hSetSubMixDestinationFinal);
NX_HLE("_ZN2nn5audio20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeES4_", hSetSubMixDestinationSub);
NX_HLE("_ZN2nn5audio18SetSubMixMixVolumeEPNS0_10SubMixTypeEPNS0_12FinalMixTypeEfii", hSetSubMixMixVolumeFinal);
NX_HLE("_ZN2nn5audio18SetSubMixMixVolumeEPNS0_10SubMixTypeES2_fii", hSetSubMixMixVolumeSub);
NX_HLE("_ZN2nn5audio15SetSubMixVolumeEPNS0_10SubMixTypeEf", hSetSubMixVolume);
NX_HLE("_ZN2nn5audio15GetSubMixNodeIdEPKNS0_10SubMixTypeE", hGetSubMixNodeId);
NX_HLE("_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvm", hAcquireVoiceSlot);
NX_HLE("_ZN2nn5audio16ReleaseVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE", hReleaseVoiceSlot);
NX_HLE("_ZN2nn5audio12IsVoiceValidEPKNS0_9VoiceTypeE", hIsVoiceValid);
NX_HLE("_ZN2nn5audio16AppendWaveBufferEPNS0_9VoiceTypeEPKNS0_10WaveBufferE", hAppendWaveBuffer);
NX_HLE("_ZN2nn5audio21GetReleasedWaveBufferEPNS0_9VoiceTypeE", hGetReleasedWaveBuffer);
NX_HLE("_ZN2nn5audio19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_12FinalMixTypeE", hSetVoiceDestinationFinal);
NX_HLE("_ZN2nn5audio19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_10SubMixTypeE", hSetVoiceDestinationSub);
NX_HLE("_ZN2nn5audio17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_12FinalMixTypeEfii", hSetVoiceMixVolumeFinal);
NX_HLE("_ZN2nn5audio17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_10SubMixTypeEfii", hSetVoiceMixVolumeSub);
NX_HLE("_ZN2nn5audio14SetVoiceVolumeEPNS0_9VoiceTypeEf", hSetVoiceVolume);
NX_HLE("_ZN2nn5audio13SetVoicePitchEPNS0_9VoiceTypeEf", hSetVoicePitch);
NX_HLE("_ZN2nn5audio16SetVoicePriorityEPNS0_9VoiceTypeEi", hSetVoicePriority);
NX_HLE("_ZN2nn5audio17SetVoicePlayStateEPNS0_9VoiceTypeENS1_9PlayStateE", hSetVoicePlayState);
NX_HLE("_ZN2nn5audio17GetVoicePlayStateEPKNS0_9VoiceTypeE", hGetVoicePlayState);
NX_HLE("_ZN2nn5audio29SetVoiceBiquadFilterParameterEPNS0_9VoiceTypeEiRKNS0_21BiquadFilterParameterE", hSetVoiceBiquadFilterParameter);
NX_HLE("_ZN2nn5audio25GetVoicePlayedSampleCountEPKNS0_9VoiceTypeE", hGetVoicePlayedSampleCount);
NX_HLE("_ZN2nn5audio20IsVoiceDroppedFlagOnEPKNS0_9VoiceTypeE", hIsVoiceDroppedFlagOn);
NX_HLE("_ZN2nn5audio14GetVoiceNodeIdEPKNS0_9VoiceTypeE", hGetVoiceNodeId);
NX_HLE("_ZN2nn5audio43GetRequiredBufferSizeForAuxSendReturnBufferEPKNS0_22AudioRendererParameterEii", hGetRequiredBufferSizeForAuxSendReturnBuffer);
NX_HLE("_ZN2nn5audio6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeEPvS7_m", hAddAuxFinal);
NX_HLE("_ZN2nn5audio6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeEPvS7_m", hAddAuxSub);
NX_HLE("_ZN2nn5audio9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeE", hRemoveAuxFinal);
NX_HLE("_ZN2nn5audio9RemoveAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeE", hRemoveAuxSub);
NX_HLE("_ZN2nn5audio14IsAuxRemovableEPKNS0_7AuxTypeE", hIsAuxRemovable);
NX_HLE("_ZN2nn5audio13SetAuxEnabledEPNS0_7AuxTypeEb", hSetAuxEnabled);
NX_HLE("_ZN2nn5audio17SetAuxInputOutputEPNS0_7AuxTypeEPKaS4_i", hSetAuxInputOutput);
NX_HLE("_ZN2nn5audio17GetAuxSampleCountEPKNS0_7AuxTypeE", hGetAuxSampleCount);
NX_HLE("_ZN2nn5audio16GetAuxSampleRateEPKNS0_7AuxTypeE", hGetAuxSampleRate);
NX_HLE("_ZN2nn5audio17ReadAuxSendBufferEPNS0_7AuxTypeEPii", hReadAuxSendBuffer);
NX_HLE("_ZN2nn5audio20WriteAuxReturnBufferEPNS0_7AuxTypeEPKii", hWriteAuxReturnBuffer);
NX_HLE("_ZN2nn5audio13AddDeviceSinkEPNS0_19AudioRendererConfigEPNS0_14DeviceSinkTypeEPNS0_12FinalMixTypeEPKaiPKc", hAddDeviceSink);
NX_HLE("_ZN2nn5audio19SetDownMixParameterEPNS0_14DeviceSinkTypeEPKNS1_16DownMixParameterE", hSetDownMixParameter);
NX_HLE("_ZN2nn5audio26SetDownMixParameterEnabledEPNS0_14DeviceSinkTypeEb", hSetDownMixParameterEnabled);
NX_HLE("_ZN2nn5audio13GetSinkNodeIdEPKNS0_14DeviceSinkTypeE", hGetSinkNodeIdDevice);
NX_HLE("_ZN2nn5audio13GetSinkNodeIdEPKNS0_22CircularBufferSinkTypeE", hGetSinkNodeIdCircular);
NX_HLE("_ZN2nn5audio42GetRequiredBufferSizeForCircularBufferSinkEPKNS0_22AudioRendererParameterEiiNS0_12SampleFormatE", hGetRequiredBufferSizeForCircularBufferSink);
NX_HLE("_ZN2nn5audio21AddCircularBufferSinkEPNS0_19AudioRendererConfigEPNS0_22CircularBufferSinkTypeEPNS0_12FinalMixTypeEPKaiPvmNS0_12SampleFormatE", hAddCircularBufferSink);
NX_HLE("_ZN2nn5audio24RemoveCircularBufferSinkEPNS0_19AudioRendererConfigEPNS0_22CircularBufferSinkTypeEPNS0_12FinalMixTypeE", hRemoveCircularBufferSink);
NX_HLE("_ZN2nn5audio22ReadCircularBufferSinkEPNS0_22CircularBufferSinkTypeEPvm", hReadCircularBufferSink);
NX_HLE("_ZN2nn5audio39AcquireAudioDeviceNotificationForOutputEPNS_2os11SystemEventE", hAcquireAudioDeviceNotificationForOutput);
NX_HLE("_ZN2nn5audio19ListAudioDeviceNameEPNS0_15AudioDeviceNameEi", hListAudioDeviceName);
NX_HLE("_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf", hSetAudioDeviceOutputVolume);
NX_HLE("_ZN2nn5audio41GetActiveAudioDeviceChannelCountForOutputEv", hGetActiveAudioDeviceChannelCountForOutput);
NX_HLE("_ZN2nn5audio15PerformanceInfoC1Ev", hPerformanceInfoCtor);
NX_HLE("_ZN2nn5audio15PerformanceInfoD1Ev", hPerformanceInfoDtor);
NX_HLE("_ZN2nn5audio15PerformanceInfo9SetBufferEPKvm", hPerformanceInfoSetBuffer);
NX_HLE("_ZN2nn5audio15PerformanceInfo15MoveToNextFrameEv", hPerformanceInfoMoveToNextFrame);
NX_HLE("_ZNK2nn5audio15PerformanceInfo10GetEntriesEPi", hPerformanceInfoGetEntries);
NX_HLE("_ZNK2nn5audio15PerformanceInfo22GetTotalProcessingTimeEv", hPerformanceInfoGetTotalProcessingTime);

}  // namespace nx::audio::hle
