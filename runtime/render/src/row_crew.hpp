// A few threads that share one large texture's rows with the renderer's own thread: laying a course's textures out and
// decoding what the card can't sample (BCn on many phones, ASTC on a PC) held a picture up for as long as one core
// took. Made at the first texture large enough; asleep otherwise.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>

namespace nx::render::detail {

class RowCrew {
public:
    using Part = std::function<void(uint64_t first, uint64_t last)>;
    // `part` over [0, rows) in pieces of `step`, on this thread and the helpers; back when every row is done. `part`
    // must not throw. A second caller meanwhile, or no thread to be had: all on the caller's.
    void run(uint64_t rows, uint64_t step, const Part& part);
    unsigned helpers() const { return helpers_; }

private:
    void start();
    void help();
    void take(const Part& part);

    std::mutex turn_;  // one job at a time
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    const Part* part_ = nullptr;
    uint64_t rows_ = 0, step_ = 1, job_ = 0;
    unsigned active_ = 0, helpers_ = 0;
    bool started_ = false;
    std::atomic<uint64_t> next_{0};
};

// The program's one, kept to its end.
RowCrew& row_crew();

}  // namespace nx::render::detail
