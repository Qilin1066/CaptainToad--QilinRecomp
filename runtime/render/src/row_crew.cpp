#include "row_crew.hpp"

#include "qilin/rt/game_priority.hpp"

#include <algorithm>
#include <system_error>
#include <thread>

namespace nx::render::detail {

RowCrew& row_crew() {
    static RowCrew* const crew = new RowCrew;  // (never destroyed: its threads sleep on it until the program ends)
    return *crew;
}

void RowCrew::start() {
    started_ = true;
    const unsigned cores = std::thread::hardware_concurrency();
    const unsigned wanted = cores >= 4 ? std::min(cores / 2 - 1, 3u) : 0;
    for (; helpers_ < wanted; ++helpers_) {
        try {
            std::thread([this] { help(); }).detach();
        } catch (const std::system_error&) {
            break;
        }
    }
}

void RowCrew::take(const Part& part) {
    for (;;) {
        const uint64_t first = next_.fetch_add(step_, std::memory_order_relaxed);
        if (first >= rows_) return;
        part(first, std::min(first + step_, rows_));
    }
}

void RowCrew::help() {
    qilin::rt::raise_game_thread();  // (the main thread waits for the piece it has taken)
    uint64_t seen = 0;
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return part_ && job_ != seen; });
        seen = job_;
        const Part& part = *part_;
        ++active_;
        lock.unlock();
        take(part);
        lock.lock();
        if (--active_ == 0) done_.notify_one();
    }
}

void RowCrew::run(uint64_t rows, uint64_t step, const Part& part) {
    if (!rows) return;
    step = std::max<uint64_t>(step, 1);
    if (rows <= step) {
        part(0, rows);
        return;
    }
    const std::unique_lock turn(turn_, std::try_to_lock);
    if (turn && !started_) start();
    if (!turn || !helpers_) {
        part(0, rows);
        return;
    }
    {
        const std::lock_guard lock(mutex_);
        part_ = &part, rows_ = rows, step_ = step;
        next_.store(0, std::memory_order_relaxed);
        ++job_;
    }
    wake_.notify_all();
    take(part);
    // One that wakes from here on finds no job; those at work finish their piece.
    std::unique_lock lock(mutex_);
    part_ = nullptr;
    done_.wait(lock, [&] { return active_ == 0; });
}

}  // namespace nx::render::detail
