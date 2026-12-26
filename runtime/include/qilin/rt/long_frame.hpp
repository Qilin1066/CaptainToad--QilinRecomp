// Why a picture came late, for the log of a computer nobody can look at. The threads that make the picture note what
// they wait for, where they wait anyway, and how much processor time each frame took; that is all that is done for a
// frame in time. One that took longer (TOAD_LONG_FRAMES=<ms>, 50 unless said, 0: never) gets a few words in the log.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace qilin::rt {

enum class WaitFor : uint8_t {
    gpu,       // the graphics card
    pictures,  // the pictures before this one to be shown
    pace,      // the picture's time
    work,      // the picture thread: something to draw
    thread,    // the game's own threads and events (its kernel)
    window,    // the display to take or show a picture
    driver,    // a call of the graphics driver that may take long
    pipeline,  // a pipeline that a draw needs
    file,      // the game's files
    save,      // the save on its way to the disk
    count
};

// For as long as it lives, this thread waits. One within another counts as the outer. `name`: of a file, say, good
// until the end.
class Waiting {
public:
    explicit Waiting(WaitFor what, const char* name = nullptr);
    ~Waiting();
    void about(const std::filesystem::path& file) { file_ = &file; }  // (good until the end)
    Waiting(const Waiting&) = delete;
    Waiting& operator=(const Waiting&) = delete;

private:
    const char* name_;
    const std::filesystem::path* file_ = nullptr;
    uint64_t since_ = 0;  // 0: within another
    WaitFor what_;
};

// The game's thread hands over a picture: its frame ends here and the next begins.
void game_frame_ends();
// The picture thread, once a pass: `pictures` shown so far; `held`: paused, or the window out of use. A line for the
// log when the newest came late, or "".
std::string look_at_frames(uint64_t pictures, bool held);
// At the end: how many came late, or "".
std::string long_frames_summary();

namespace detail {
uint64_t thread_work_ns();  // the processor time this thread has had (0: not known)
struct ProcessorUse {
    uint64_t at_ns = 0;
    uint64_t busy = 0, total = 0;  // all processors' time, in the system's own units (total 0: not known)
    uint64_t own_ns = 0;           // this program's
};
ProcessorUse processor_use();
struct ProgramUse {
    uint64_t at_ns = 0;
    uint64_t faults = 0, disk_faults = 0;  // pages mapped in; of them read from the disk, where the system says
    uint64_t read_bytes = 0;            // read by this program (from the disk or the system's cache)
};
ProgramUse program_use();
unsigned processors();
}  // namespace detail

}  // namespace qilin::rt
