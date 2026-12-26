#pragma once
// TOAD_GPU_TIMING: what each frame cost, for measuring (the renderer's main-thread side; renderer.cpp feeds it).
//
//   TOAD_GPU_TIMING=1       a summary every 256 presents and at shutdown on stderr
//   TOAD_GPU_TIMING=<file>  that, and one CSV line a frame in the file
//
// A frame is the work between two presents. Per frame:
// - wall: the main thread's present to present (what the display shows: its jitter is the pacing's);
// - game: the game's present to present (its thread, posted with the present);
// - gpu: the GPU's time on the frame's command buffers (timestamps at each one's start and end, summed);
// - replay: the main thread replaying the frame's work (command lists, textures, programs), present excluded;
// - present: the main thread's present (copy, the display's blit, the fence waits there);
// - fence: the main thread waiting for an older command buffer before reusing it;
// - ahead: the game blocked in its present (more frames ahead of the replay than allowed);
// - sync: game threads blocked in finish() (nvnSyncWait, nvnQueueFinish), and how many times.
#include <cstdint>
#include <cstdio>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "qilin/host/vulkan.hpp"

namespace nx::render::detail {

// The game side's measures, handed over with each present (render.cpp's present()).
struct GameTimes {
    uint64_t posted_ns = 0;        // when the game presented (steady clock)
    uint64_t ahead_ns = 0;         // since its last present: blocked in present()
    uint64_t sync_ns = 0;          // since its last present: all threads blocked in finish()
    uint64_t syncs = 0;            // finish() calls
    uint64_t flipped_ns = 0;       // when the game went on from its present before (render::flipped; 0: unknown)
};

class FrameTiming {
public:
    FrameTiming(const qilin::host::Gpu& gpu, size_t slots, std::string_view timing = {});
    ~FrameTiming();
    FrameTiming(const FrameTiming&) = delete;
    FrameTiming& operator=(const FrameTiming&) = delete;
    bool on() const { return on_ || live_; }
    // Measured for the frame-time overlay, whatever TOAD_GPU_TIMING says: a smoothed frame's costs in milliseconds.
    void set_live(bool on);
    struct Cost {
        double gpu_ms = 0, replay_ms = 0;  // 0: not known (yet)
    };
    Cost cost() const { return live_ ? cost_ : Cost{}; }

    // A command buffer in slot `slot` begins (outside any pass) and ends, for frame `frame`.
    void begin(VkCommandBuffer cmd, size_t slot, uint64_t frame);
    void end(VkCommandBuffer cmd, size_t slot);
    void reaped(size_t slot);  // its fence signalled: the timestamps are there
    void add_replay(uint64_t frame, uint64_t ns) { rec(frame).replay_ns += ns; }
    void add_present(uint64_t frame, uint64_t ns) { rec(frame).present_ns += ns; }
    void add_fence(uint64_t frame, uint64_t ns) { rec(frame).fence_ns += ns; }
    // Frame `frame` presented at `now_ns` (main thread), with the game's measures.
    void presented(uint64_t frame, uint64_t now_ns, const GameTimes& game);
    void break_interval() {
        last_wall_.reset();
        last_game_ = last_flip_ = 0;
    }

private:
    struct Rec {
        uint64_t wall_ns = 0, game_ns = 0, gpu_ns = 0, replay_ns = 0, present_ns = 0, fence_ns = 0;
        uint64_t ahead_ns = 0, sync_ns = 0, syncs = 0, flip_ns = 0;
        uint32_t submits = 0, pending = 0;
        bool presented = false;
    };
    Rec& rec(uint64_t frame) { return recs_[frame]; }
    void write_csv(uint64_t frame, const Rec& r);
    void close_csv(bool failed = false);
    void finish(uint64_t frame, const Rec& r);
    void summary();
    void make_pool();

    const qilin::host::Gpu& gpu_;
    size_t slots_ = 0;
    bool on_ = false, live_ = false, pool_tried_ = false;
    Cost cost_;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    double period_ns_ = 1.0;
    uint64_t mask_ = ~uint64_t{0};
    std::vector<std::optional<uint64_t>> slot_frame_;  // the frame each active slot's command buffer belongs to
    std::map<uint64_t, Rec> recs_;
    std::optional<uint64_t> last_wall_;
    uint64_t last_game_ = 0, last_flip_ = 0;
    FILE* csv_ = nullptr;
    // Written by another thread, 64 rows at a time: a busy disk held the picture thread up for a second at a flush, and the
    // file then told of long frames that were its own doing.
    std::string csv_rows_;
    std::future<bool> csv_written_;
    std::string csv_path_;
    std::vector<Rec> window_;  // finished frames since the last summary
    uint64_t window_first_ = 0, window_last_ = 0;
};

// TOAD_GPU_PASSES=1: the graphics card's time by pass (its targets, formats and size), and what lies between passes
// (copies, compute, barriers), as a mean over 256 presents on stderr, the dearest first.
class PassTiming {
public:
    PassTiming(const qilin::host::Gpu& gpu, size_t slots);
    ~PassTiming();
    PassTiming(const PassTiming&) = delete;
    PassTiming& operator=(const PassTiming&) = delete;
    bool on() const { return pool_ != VK_NULL_HANDLE; }
    void begin(VkCommandBuffer cmd, size_t slot);
    // What follows in the slot's command buffer, up to the next mark, is `what`.
    void mark(VkCommandBuffer cmd, size_t slot, std::string what);
    void end(VkCommandBuffer cmd, size_t slot) { mark(cmd, slot, {}); }
    void reaped(size_t slot);
    void presented();

private:
    static constexpr uint32_t kMarks = 512;  // a command buffer's; more go to the last one's account
    struct Sum {
        double ns = 0;
        uint64_t times = 0;
    };
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    double period_ns_ = 1;
    uint64_t mask_ = 0;
    std::vector<std::vector<std::string>> marks_;  // per slot
    std::map<std::string, Sum> sums_;
    uint32_t presents_ = 0;
};

}  // namespace nx::render::detail
