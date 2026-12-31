// Actual SDL callbacks run concurrently with producers; ctest bounds hangs.
#include "qilin/host/audio.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <vector>
int main() {
    using qilin::host::AudioOut;
    // The stats from now on, added up: over at least `least_ms`, then until the device has called back,
    // at most 5 s more. (A fixed wait failed under load: the device's thread can get no time for 100 ms
    // and more, so the callbacks read 0. Nothing is pushed here: the pushes are counted, and pushing
    // with no callback for a second would take the device for lost.)
    const auto stats_after = [](AudioOut& out, unsigned least_ms) {
        AudioOut::Stats total{};
        double queued_ms = 0;
        const uint64_t start = SDL_GetTicksNS(), least = uint64_t(least_ms) * 1'000'000, most = least + 5'000'000'000;
        for (uint64_t waited = 0; waited < least || (total.callbacks == 0 && waited < most); waited = SDL_GetTicksNS() - start) {
            SDL_Delay(10);
            const auto s = out.take_stats();
            queued_ms += s.average_ms * s.pushes;
            total.max_ms = s.max_ms > total.max_ms ? s.max_ms : total.max_ms;
            total.ratio = s.ratio;
            total.dropped_ms += s.dropped_ms;
            total.pushes += s.pushes, total.empty += s.empty, total.dropped += s.dropped, total.callbacks += s.callbacks;
            total.open_failures += s.open_failures, total.recoveries += s.recoveries, total.outage_ms += s.outage_ms;
        }
        total.average_ms = total.pushes ? queued_ms / total.pushes : 0;
        return total;
    };
    // A missing backend must not terminate the game. Real SDL initialisation
    // fails, samples are dropped, then the same object recovers on a retry.
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "qilin-invalid-audio-driver", SDL_HINT_OVERRIDE);
    {
        AudioOut out;
        std::vector<int16_t> silence(4096 * 2, 0);
        out.set_volume(25, true);  // retained during the outage
        out.push(silence.data(), 1600, 32000);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE);
        SDL_Delay(1100);
        // (The device is opened on a thread of its own, the pushes meanwhile going nowhere.)
        const uint64_t most = SDL_GetTicksNS() + 5'000'000'000;
        do out.push(silence.data(), 4096, 32000), SDL_Delay(5);
        while (!out.stream_device_for_test() && SDL_GetTicksNS() < most);
        const auto stats = stats_after(out, 100);
        if (stats.open_failures == 0 || stats.recoveries != 1 || stats.outage_ms < 49 || stats.callbacks == 0) {
            std::printf("FAIL outage failures=%u recoveries=%u lost_ms=%.1f callbacks=%u\n",
                        stats.open_failures, stats.recoveries, stats.outage_ms, stats.callbacks);
            return 1;
        }
    }
    if (SDL_WasInit(SDL_INIT_AUDIO)) { std::puts("FAIL leaked audio subsystem after recovery"); return 1; }
    // Do not release another owner's reference when this AudioOut closes.
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return 1;
    { AudioOut out; }
    if (!SDL_WasInit(SDL_INIT_AUDIO)) { std::puts("FAIL lost another owner's audio subsystem"); return 1; }
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    // A sound device by name (the settings' sound_device): one the system lists plays; one that
    // isn't connected plays on the default. Neither leaves the subsystem running.
    {
        const auto devices = AudioOut::playback_devices();
        if (devices.empty() || SDL_WasInit(SDL_INIT_AUDIO)) { std::puts("FAIL no playback devices listed (dummy driver)"); return 1; }
        for (const std::string& name : {devices.front(), std::string("qilin: no such device")}) {
            AudioOut out(name);
            std::vector<int16_t> silence(4096 * 2, 0);
            out.push(silence.data(), 4096, 32000);
            const auto stats = stats_after(out, 60);
            if (stats.open_failures != 0 || stats.callbacks == 0) {
                std::printf("FAIL device \"%s\": failures=%u callbacks=%u\n", name.c_str(), stats.open_failures, stats.callbacks);
                return 1;
            }
        }
        if (SDL_WasInit(SDL_INIT_AUDIO)) { std::puts("FAIL leaked audio subsystem after a named device"); return 1; }
        // A device by name that stops asking for sound (unplugged): after a second of it, the
        // system's default, while the game keeps pushing.
        AudioOut out(devices.front());
        std::vector<int16_t> silence(160 * 2, 0);
        for (int i = 0; i < 20; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        out.stop_device_for_test();
        (void)out.take_stats();
        for (int i = 0; i < 700; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        const auto stats = out.take_stats();
        if (stats.recoveries != 1 || stats.callbacks == 0) {
            std::printf("FAIL unplugged device: recoveries=%u callbacks=%u\n", stats.recoveries, stats.callbacks);
            return 1;
        }
    }
    // SDL's word that the device chosen by name was unplugged: its callback goes on (a "zombie" that
    // takes the sound and drops it), so only the event tells. The system's default takes over at once.
    {
        const auto devices = AudioOut::playback_devices();
        AudioOut out(devices.front());
        std::vector<int16_t> silence(160 * 2, 0);
        for (int i = 0; i < 10; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        const uint32_t was = out.stream_device_for_test();
        SDL_Event gone{};
        gone.type = SDL_EVENT_AUDIO_DEVICE_REMOVED;
        gone.adevice.which = was + 12345;  // another device: not ours
        SDL_PushEvent(&gone);
        out.push(silence.data(), 160, 32000);
        const bool kept = out.stream_device_for_test() == was && out.on_named_device_for_test();
        gone.adevice.which = was;
        SDL_PushEvent(&gone);
        const uint64_t start = SDL_GetTicksNS();
        bool moved = false;
        while (!moved && SDL_GetTicksNS() - start < 10'000'000'000) {
            out.push(silence.data(), 160, 32000), SDL_Delay(5);
            moved = out.stream_device_for_test() != 0 && out.stream_device_for_test() != was && !out.on_named_device_for_test();
        }
        if (!was || !kept || !moved) {
            std::printf("FAIL a removed device: %s, %s\n", kept ? "kept for another's removal" : "lost for another's removal",
                        moved ? "the default took over" : "not left for the default");
            return 1;
        }
    }
    // Another layout (5.1): the stream opened again for it, the pushes never waiting, and back to stereo while the
    // 5.1 one may still be opening.
    {
        AudioOut out;
        std::vector<int16_t> silence(160 * 6, 0);
        for (int i = 0; i < 10; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        for (const unsigned channels : {6u, 2u, 6u}) {
            out.push(silence.data(), 160, 32000, channels);
            out.push(silence.data(), 160, 48000, channels);
        }
        const uint64_t most = SDL_GetTicksNS() + 5'000'000'000;
        do out.push(silence.data(), 160, 32000, 6), SDL_Delay(5);
        while (!out.stream_device_for_test() && SDL_GetTicksNS() < most);
        (void)out.take_stats();
        for (int i = 0; i < 20; ++i) out.push(silence.data(), 160, 32000, 6), SDL_Delay(5);
        const auto stats = stats_after(out, 60);
        if (!out.stream_device_for_test() || stats.pushes < 20 || stats.callbacks == 0 || stats.open_failures != 0) {
            std::printf("FAIL another layout: pushes=%u callbacks=%u failures=%u\n", stats.pushes, stats.callbacks, stats.open_failures);
            return 1;
        }
    }
    // A device by name that stays listed and opens but never asks for sound: each time it is taken
    // back it goes quiet again, so it is taken back further apart (2, 4, 8 s... on the default), not every 3 s.
    {
        const auto devices = AudioOut::playback_devices();
        AudioOut out(devices.front());
        std::vector<int16_t> silence(160 * 2, 0);
        int returns = 0;
        bool was_named = true;
        const uint64_t until = SDL_GetTicksNS() + 8'000'000'000;
        while (SDL_GetTicksNS() < until) {
            const bool named = out.on_named_device_for_test();
            if (named) out.stop_device_for_test();  // (again on each reopen: a device that stays quiet)
            returns += named && !was_named;
            was_named = named;
            out.push(silence.data(), 160, 32000), SDL_Delay(5);
        }
        if (returns > 1) {  // (every 3 s before: quiet 1 s, then 1 s without sound, then 1 s on the default)
            std::printf("FAIL a quiet listed device was taken back %d times in 8 s\n", returns);
            return 1;
        }
    }
    for (int cycle = 0; cycle < 3; ++cycle) {
        AudioOut out;
        std::vector<int16_t> samples(8192 * 2, 1000);
        std::thread producer([&] {
            for (int i = 0; i < 300; ++i) {
                const unsigned rate = i % 2 ? 48000u : 32000u;
                out.push(samples.data(), 4096, rate);
                SDL_Delay(1);
            }
        });
        std::thread second([&] { for (int i = 0; i < 100; ++i) { out.push(samples.data(), 160, 32000); SDL_Delay(2); } });
        for (unsigned i = 0; i < 200; ++i) { out.set_volume(i % 101, i % 3 == 0); SDL_Delay(1); }
        producer.join(); second.join();
        out.push(samples.data(), 8192, 32000);
        const auto stats = stats_after(out, 60);
        if (stats.callbacks == 0 || stats.dropped == 0 || stats.pushes != 401 || stats.ratio < .995 || stats.ratio > 1.005) {
            std::printf("FAIL callbacks=%u drops=%u pushes=%u ratio=%f\n", stats.callbacks, stats.dropped, stats.pushes, stats.ratio);
            return 1;
        }
        out.push(nullptr, 0, 0);
    }
    std::puts("outage recovery, subsystem ownership, concurrent callbacks, formats, volume, a device by name and shutdown: passed");
    // The queue's limits for a latency and a device's period (sound_latency, Billy Hatcher's [sound] latency).
    {
        using qilin::host::audio_limits;
        const auto a = audio_limits(40, 10), b = audio_limits(10, 2.7), c = audio_limits(15, 0), d = audio_limits(40, 21.3);
        if (a.target_ms != 40 || a.cap_ms != 80 || std::fabs(b.target_ms - 15.4) > 1e-9 || c.target_ms != 15 || c.cap_ms != 35 ||
            std::fabs(d.target_ms - 52.6) > 1e-9) {
            std::printf("FAIL audio_limits: %f/%f %f %f/%f %f\n", a.target_ms, a.cap_ms, b.target_ms, c.target_ms, c.cap_ms, d.target_ms);
            return 1;
        }
        const auto invalid = audio_limits(std::numeric_limits<double>::quiet_NaN(),
                                          std::numeric_limits<double>::infinity());
        const auto huge = audio_limits(std::numeric_limits<double>::max(), 0);
        if (!std::isfinite(invalid.target_ms) || !std::isfinite(invalid.cap_ms) ||
            !std::isfinite(huge.target_ms) || !std::isfinite(huge.cap_ms) || huge.cap_ms < huge.target_ms) {
            std::puts("FAIL invalid audio limits");
            return 1;
        }
    }
    // The latency setting: what is queued at each push, with the game's cadence (5 ms of sound every
    // 5 ms), over 2 s once settled. (Without the environment's period, set for the tests above: a
    // latency under the default asks for its own.) A computer busy with something else holds the pushes or the device up:
    // one try of three has to be right.
    SDL_UnsetEnvironmentVariable(SDL_GetEnvironment(), "SDL_AUDIO_DEVICE_SAMPLE_FRAMES");
    const auto latency_kept = [](unsigned latency) {
        AudioOut out({}, latency);
        std::atomic<bool> stop{false};
        std::thread producer([&] {
            std::vector<int16_t> samples(160 * 2, 0);
            uint64_t next = SDL_GetTicksNS();
            while (!stop.load()) {
                out.push(samples.data(), 160, 32000);
                next += 5'000'000;
                // (SDL_DelayPrecise: to the tenth of a millisecond; a plain sleep on Windows can come 15 ms late.)
                if (const uint64_t now = SDL_GetTicksNS(); next > now) SDL_DelayPrecise(next - now);
            }
        });
        SDL_Delay(1000);
        out.take_stats();
        SDL_Delay(2000);
        const auto s = out.take_stats();
        stop.store(true);
        producer.join();
        std::printf("latency %u: aiming for %.1f ms, %.1f ms queued on average, %.1f at most, a %.1f ms device period; "
                    "ran dry %u times, dropped %u times, played at %.4fx\n",
                    latency, out.target_ms(), s.average_ms, s.max_ms, out.device_period_ms(), s.empty, s.dropped, s.ratio);
        // (The dummy device sleeps whole milliseconds a period, at 44.1 kHz: a period under 10 ms isn't
        // a whole number of them, and it plays up to 25% fast, running dry whatever is queued. The
        // queue is only held to account where the device keeps time.)
        const bool keeps_time = out.device_period_ms() >= 10.0;
        if (s.pushes < 300 || s.callbacks == 0 || s.average_ms > s.max_ms || out.target_ms() < double(latency) ||
            (keeps_time && std::fabs(s.average_ms - out.target_ms()) > out.target_ms() * 0.5)) {
            std::printf("latency %u: %u pushes, %u callbacks, %.1f ms queued against %.1f\n", latency, s.pushes, s.callbacks,
                        s.average_ms, out.target_ms());
            return false;
        }
        if (latency < AudioOut::kDefaultLatencyMs && out.device_period_ms() > std::clamp((double(latency) - 10.0) / 2.0, 2.0, 10.0) + 0.5) {
            std::printf("latency %u: the device wasn't asked for a shorter period (%.1f ms)\n", latency, out.device_period_ms());
            return false;
        }
        return true;
    };
    for (const unsigned latency : {AudioOut::kDefaultLatencyMs, 30u, 20u, 16u, AudioOut::kLeastLatencyMs}) {
        if (!latency_kept(latency) && !latency_kept(latency) && !latency_kept(latency)) {
            std::printf("FAIL latency %u, three times\n", latency);
            return 1;
        }
    }
    std::puts("the latency setting: passed");
    // SDL moves a stream on the default device to the new default when the system's changes, and
    // that device takes its sound in pieces of its own size: the queue's target follows the period
    // push reads again. Here the limits are set as for a device of 1024 frames at 48 kHz, and within
    // half a second push reads the dummy device's own short one (the latency's) and goes back to it.
    {
        AudioOut out({}, AudioOut::kLeastLatencyMs);
        std::vector<int16_t> silence(160 * 2, 0);
        for (int i = 0; i < 40; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        const double own = out.device_period_ms(), own_target = out.target_ms();
        out.set_device_period_for_test(21.3);
        const bool followed = out.device_period_ms() == 21.3 && out.target_ms() == qilin::host::audio_limits(10 + out.buffer_ahead_ms(), 21.3).target_ms;
        for (int i = 0; i < 150 && out.device_period_ms() != own; ++i) out.push(silence.data(), 160, 32000), SDL_Delay(5);
        if (own <= 0 || own > 10 || !followed || out.device_period_ms() != own || out.target_ms() != qilin::host::audio_limits(10 + out.buffer_ahead_ms(), own).target_ms) {
            std::printf("FAIL the device's period isn't followed: %.1f ms (target %.1f), then %s, %.1f ms (target %.1f)\n", own, own_target,
                        followed ? "followed" : "not followed", out.device_period_ms(), out.target_ms());
            return 1;
        }
        std::puts("a device's period read again: followed");
    }
    // The buffer-ahead: 20 ms more each dry run, 200 ms in all at most, 10 ms back after each calm
    // 30 s, never under the latency asked for.
    {
        using qilin::host::AudioBufferAhead;
        using namespace std::chrono_literals;
        AudioBufferAhead a;
        const auto t0 = std::chrono::steady_clock::now();
        bool ok = a.ran_dry(40, t0) && a.extra_ms() == 20 && a.ran_dry(40, t0 + 1s) && a.extra_ms() == 40;
        for (int i = 0; i < 10; ++i) a.ran_dry(40, t0 + 2s);
        ok = ok && a.extra_ms() == 160 && !a.ran_dry(40, t0 + 2s);  // 40 + 160: the most
        ok = ok && !a.calm(t0 + 31s) && a.calm(t0 + 32s) && a.extra_ms() == 150;  // 30 s from the last dry run
        ok = ok && !a.calm(t0 + 50s) && a.calm(t0 + 62s) && a.extra_ms() == 140;
        for (int i = 3; i < 20; ++i) a.calm(t0 + std::chrono::seconds(32 + 30 * i));
        ok = ok && a.extra_ms() == 0 && !a.calm(t0 + 3000s);
        AudioBufferAhead high;
        ok = ok && !high.ran_dry(200, t0) && high.extra_ms() == 0;  // asked for the most already
        AudioBufferAhead batch;
        ok = ok && batch.ran_dry(40, t0, 3) && batch.extra_ms() == 60;
        ok = ok && batch.ran_dry(40, t0 + 1s, std::numeric_limits<uint64_t>::max()) && batch.extra_ms() == 160;
        ok = ok && !batch.ran_dry(40, t0 + 2s, 0) && batch.calm(t0 + 31s) && batch.extra_ms() == 150;
        if (!ok) {
            std::printf("FAIL the buffer-ahead: %.1f ms extra\n", a.extra_ms());
            return 1;
        }
        std::puts("the buffer-ahead: passed");
    }
    {
        // SDL opens a new default device with the old one held, for as long as that takes (a Bluetooth headset): the thread
        // that feeds the sound mustn't wait for it, nor take the output for lost. (Here a second stream on the same device
        // whose mix takes 1.8 s: SDL holds the device meanwhile.)
        AudioOut out;
        const std::vector<int16_t> silence(160 * 2, 0);
        const auto play_for = [&](Uint64 ms) {  // the longest turn
            Uint64 longest = 0;
            for (const Uint64 end = SDL_GetTicks() + ms; SDL_GetTicks() < end; SDL_DelayPrecise(5'000'000)) {
                const Uint64 from = SDL_GetTicks();
                out.push(silence.data(), 160, 32000);
                longest = std::max(longest, SDL_GetTicks() - from);
            }
            return longest;
        };
        play_for(400);
        static std::atomic<bool> held{false};
        SDL_AudioStream* other = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr, nullptr, nullptr);
        const bool set = other && SDL_SetAudioPostmixCallback(SDL_GetAudioStreamDevice(other), [](void*, const SDL_AudioSpec*, float*, int) {
            if (!held.exchange(true)) SDL_Delay(1800);
        }, nullptr) && SDL_ResumeAudioStreamDevice(other);
        const Uint64 longest = play_for(2100);
        const std::string lost = out.take_stats().recoveries ? "opened again" : "";
        SDL_DestroyAudioStream(other);
        if (!set || !held.load() || longest > 700 || !lost.empty()) {
            std::printf("FAIL a device held for 1.8 s: %sheld, the longest turn %d ms, \"%s\"\n", held.load() ? "" : "not ", static_cast<int>(longest),
                        lost.c_str());
            return 1;
        }
        std::printf("a device held for 1.8 s: the longest turn %d ms\n", static_cast<int>(longest));
    }
    // What reaches the device, on SDL's driver that writes a file: a steady tone paused, resumed, at another volume and
    // closed never jumps by more than the ramps' steps. (A computer busy with something else can hold any of its threads
    // up for longer than the output keeps ready: one try of three has to be without a jump.)
    {
        const auto file = std::filesystem::temp_directory_path() / ("qilin_audio_out_" + std::to_string(SDL_GetTicksNS()) + "_" +
                                                                    std::to_string(SDL_GetPerformanceCounter()) + ".raw");
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "disk", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DISK_OUTPUT_FILE, reinterpret_cast<const char*>(file.u8string().c_str()), SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_FORMAT, "F32LE", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_FREQUENCY, "48000", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_CHANNELS, "2", SDL_HINT_OVERRIDE);
        // Whether what `use` plays reaches the device's file without a click.
        const auto smooth = [&file](const char* what, size_t least, auto&& use) {
            {
                AudioOut out;
                const std::vector<int16_t> tone(480 * 2, 16384);
                use(out, [&](int times) {
                    for (int i = 0; i < times; ++i) out.push(tone.data(), 480, 48000), SDL_DelayPrecise(10'000'000);
                });
            }
            std::vector<float> got;
            {
                std::ifstream in(file, std::ios::binary);
                const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                got.resize(bytes.size() / sizeof(float));
                if (!got.empty()) std::memcpy(got.data(), bytes.data(), got.size() * sizeof(float));
            }
            std::error_code ec;
            std::filesystem::remove(file, ec);
            float step = 0, last = 0, most = 0;
            for (size_t i = 0; i < got.size(); i += 2) {
                step = std::max(step, std::fabs(got[i] - last));
                most = std::max(most, got[i]);
                last = got[i];
            }
            std::printf("to the device, %s: %zu frames, the loudest %.3f, the largest step %.4f, the last %.3f\n", what, got.size() / 2, most, step, last);
            return got.size() / 2 >= least && std::fabs(most - 0.5f) <= 0.01f && step <= 0.03f && std::fabs(last) <= 0.01f;
        };
        const auto one_of_three = [&](const char* what, size_t least, const auto& use) {
            for (int attempt = 0; attempt < 3; ++attempt)
                if (smooth(what, least, use)) return true;
            return false;
        };
        if (!one_of_three("a pause, a volume", 24000, [](AudioOut& out, const auto& play) {
                play(40);
                out.set_paused(true);
                SDL_Delay(50);
                out.set_paused(false);
                play(40);
                out.set_volume(50);
                play(20);
            })) {
            std::puts("FAIL a pause, a volume change or the end of the output clicks");
            return 1;
        }
        // One held up, that asks for its 128 frames every 32 ms or so: the ramp to nothing takes it four times that.
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "128", SDL_HINT_OVERRIDE);
        SDL_SetHintWithPriority(SDL_HINT_AUDIO_DISK_TIMESCALE, "16", SDL_HINT_OVERRIDE);
        if (!one_of_three("held up", 1000, [](AudioOut&, const auto& play) { play(60); })) {
            std::puts("FAIL the end of the output clicks on a device that is held up");
            return 1;
        }
    }
    return 0;
}
