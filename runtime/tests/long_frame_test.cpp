// What the log says of a picture that came late: made late here in each of the ways, and not a word of those in time.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include "qilin/rt/long_frame.hpp"

using namespace qilin::rt;

namespace {

int g_failed = 0;
void check(bool ok, const char* what, const std::string& line = {}) {
    if (ok) return;
    std::printf("long_frame_test: FAILED: %s\n  %s\n", what, line.c_str());
    ++g_failed;
}
uint64_t steady() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
void rest(int milliseconds) { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); }
void work(int milliseconds) {  // of the thread's own time, however busy the computer is
    const uint64_t from = detail::thread_work_ns();
    while (detail::thread_work_ns() - from < uint64_t(milliseconds) * 1'000'000) {}
}
bool has(const std::string& line, const char* part) { return line.find(part) != std::string::npos; }

uint64_t g_pictures = 0;
// One picture: the game's part on a thread of its own, then its showing here.
template <class Game, class Show>
std::string picture(Game game, Show show) {
    game();
    game_frame_ends();
    show();
    return look_at_frames(++g_pictures, false);
}

// A second after the last line, both threads' frames begin.
void again() {
    rest(1050);
    (void)look_at_frames(++g_pictures, true);
    (void)look_at_frames(g_pictures, false);
    game_frame_ends();
}

// What it costs.
void cost() {
    const auto usual = [](auto part) {
        std::array<uint64_t, 501> took;
        for (uint64_t& ns : took) {
            const uint64_t t = steady();
            for (int k = 0; k < 20; ++k) part();
            ns = (steady() - t) / 20;
        }
        std::ranges::nth_element(took, took.begin() + took.size() / 2);
        return static_cast<unsigned long long>(took[took.size() / 2]);
    };
    std::printf("cost: %llu ns a wait, %llu ns a frame of the two threads; %llu ns a look at the program (ten a second), "
                "%llu ns at the processors (two a second)\n", usual([] { const Waiting w(WaitFor::thread); }),
                usual([] { game_frame_ends(), (void)look_at_frames(++g_pictures, false); }),
                usual([] { (void)detail::program_use(); }), usual([] { (void)detail::processor_use(); }));
}

}  // namespace

int main() {
    const auto nothing = [] {};
    (void)detail::thread_work_ns();
    rest(1100);  // (the processor's rate is measured over the first second)
    {
        const uint64_t wall = steady(), own = detail::thread_work_ns();
        work(60);
        const uint64_t had = detail::thread_work_ns() - own;
        check(had >= 60'000'000 && steady() - wall >= 55'000'000, "a thread's work isn't more than the time that went by");
        const uint64_t before = detail::thread_work_ns();
        rest(60);
        check(detail::thread_work_ns() - before < 20'000'000, "a thread that sleeps doesn't work");
    }
    for (int k = 0; k < 70; ++k) {  // the start, and pictures in time
        const std::string line = picture(nothing, [] { rest(1); });
        if (g_pictures <= 60) check(line.empty(), "nothing said of the start", line);
    }

    again();
    std::string line = picture([] { work(90); }, nothing);
    check(has(line, ("long frame: picture " + std::to_string(g_pictures) + " ").c_str()) && has(line, "The game's thread") && has(line, "worked "), "a frame of work", line);
    check(has(line, "page faults"), "what the program used, looked at in between by a thread of its own", line);
    std::printf("%s\n", line.c_str());

    const std::filesystem::path file = std::filesystem::path("somewhere") / "Course.szs";
    again();
    line = picture([&] {
        Waiting w(WaitFor::file);
        w.about(file);
        const Waiting within(WaitFor::thread);
        rest(80);
    }, nothing);
    check(has(line, "for the game's files") && has(line, "Course.szs") && !has(line, "for the game's other threads"), "a file the game's thread waits for", line);
    std::printf("%s\n", line.c_str());

    again();
    line = picture([&] {
        Waiting w(WaitFor::file, "(being opened)");
        w.about(file);
        rest(80);
    }, nothing);
    check(has(line, "(being opened) Course.szs"), "which file is slow to open", line);

    again();
    line = picture([&] {
        std::thread reader([&] {
            Waiting w(WaitFor::file);
            w.about(file);
            rest(80);
        });
        const Waiting w(WaitFor::thread);
        reader.join();
    }, nothing);
    check(has(line, "for the game's other threads") && has(line, "another thread") && has(line, "Course.szs"),
          "a file another thread waits for", line);
    std::printf("%s\n", line.c_str());

    again();
    line = picture([] { rest(80); }, nothing);
    check(has(line, "stopped otherwise"), "a stop nobody noted", line);
    std::printf("%s\n", line.c_str());

    const uint64_t told = steady();
    line = picture([] { rest(80); }, nothing);
    check(line.empty() || steady() - told > 900'000'000, "one line a second at most", line);
    (void)look_at_frames(g_pictures, true);
    rest(80);
    (void)look_at_frames(++g_pictures, true);
    check(look_at_frames(++g_pictures, false).empty(), "a pause is no long frame");
    check(has(long_frames_summary(), "long frames: "), "the count at the end", long_frames_summary());
    std::printf("%s\n", long_frames_summary().c_str());
    cost();
    if (!g_failed) std::printf("long_frame_test: ok\n");
    return g_failed != 0;
}
