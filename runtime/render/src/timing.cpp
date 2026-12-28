// TOAD_GPU_TIMING (timing.hpp).
#include "timing.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace nx::render::detail {

namespace {
constexpr size_t kSummaryFrames = 256;

struct Spread {
    double mean = 0, p50 = 0, p95 = 0, p99 = 0, max = 0, sd = 0;
    size_t count = 0;
};

Spread spread(std::span<double> v) {
    Spread s;
    if (v.empty()) return s;
    s.count = v.size();
    double sum = 0;
    for (double x : v) sum += x;
    s.mean = sum / double(v.size());
    double var = 0;
    for (double x : v) var += (x - s.mean) * (x - s.mean);
    s.sd = std::sqrt(var / double(v.size()));
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return v[std::min(v.size() - 1, size_t(q * double(v.size() - 1) + 0.5))]; };
    s.p50 = at(0.5), s.p95 = at(0.95), s.p99 = at(0.99), s.max = v.back();
    return s;
}
}  // namespace

FrameTiming::FrameTiming(const qilin::host::Gpu& gpu, size_t slots, std::string_view timing) : gpu_(gpu), slots_(slots) {
    const auto path = timing.empty() ? qilin::rt::environment_path("TOAD_GPU_TIMING") : qilin::native_path(timing);
    if (path.empty()) return;
    const auto text = qilin::utf8_path(path);
    const auto on = qilin::rt::parse_switch(text);  // 1/on/yes, 0/off/no, or a CSV filename
    if (on && !*on) return;
    on_ = true;
    window_.reserve(kSummaryFrames);
    if (!on) {
        csv_path_ = text;
        std::error_code ec;
        const auto status = std::filesystem::status(path, ec);
        if ((!ec && std::filesystem::is_regular_file(status)) ||
            (!std::filesystem::exists(status) && (!ec || ec == std::errc::no_such_file_or_directory)))
            csv_ = qilin::rt::open_file(path, "w");
        if (!csv_ ||
            std::fputs("frame,wall_ms,game_ms,gpu_ms,submits,replay_ms,present_ms,fence_ms,ahead_ms,sync_ms,syncs,flip_ms\n",
                       csv_) < 0)
            close_csv(true);
    }
    try {
        make_pool();
    } catch (...) {
        close_csv();
        throw;
    }
}

void FrameTiming::set_live(bool on) {
    if (on == live_) return;
    live_ = on;
    cost_ = {};
    if (on) make_pool();
    else if (!on_) recs_.clear(), break_interval();  // (a command buffer still under way finds no record: nothing to add)
}

void FrameTiming::make_pool() {
    if (std::exchange(pool_tried_, true)) return;
    const qilin::host::Gpu& gpu = gpu_;
    const size_t slots = slots_;
    device_ = gpu.device;
    slot_frame_.resize(slots);
    if (!device_ || !gpu.physical || !slots) return;
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, families.data());
    const uint32_t bits = gpu.family < n ? families[gpu.family].timestampValidBits : 0;
    if (!bits) {
        qilin::host::note("render timing: the queue has no timestamps: no GPU times");
        return;
    }
    mask_ = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    period_ns_ = double(gpu.properties.limits.timestampPeriod);
    if (!std::isfinite(period_ns_) || period_ns_ <= 0 || slots > std::numeric_limits<uint32_t>::max() / 2u) return;
    VkQueryPoolCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = uint32_t(2 * slots);
    if (const auto result = vkCreateQueryPool(device_, &ci, nullptr, &pool_); result != VK_SUCCESS) {
        pool_ = VK_NULL_HANDLE;
        if (result == VK_ERROR_DEVICE_LOST) qilin::host::check(result, "vkCreateQueryPool");
        qilin::host::note("render timing: can't create the timestamp query pool (%d): no GPU times", int(result));
    }
}

FrameTiming::~FrameTiming() {
    if (pool_) vkDestroyQueryPool(device_, pool_, nullptr);
    for (const auto& [frame, record] : recs_)
        if (record.presented && !record.pending) finish(frame, record);
    if (!window_.empty()) summary();
    close_csv();
}

void FrameTiming::begin(VkCommandBuffer cmd, size_t slot, uint64_t frame) {
    if (!on() || slot >= slot_frame_.size() || slot_frame_[slot]) return;
    slot_frame_[slot] = frame;
    Rec& r = rec(frame);
    ++r.submits, ++r.pending;
    if (!pool_) return;
    vkCmdResetQueryPool(cmd, pool_, uint32_t(2 * slot), 2);
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, pool_, uint32_t(2 * slot));
}

void FrameTiming::end(VkCommandBuffer cmd, size_t slot) {
    if (!pool_ || slot >= slot_frame_.size() || !slot_frame_[slot]) return;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, pool_, uint32_t(2 * slot + 1));
}

void FrameTiming::reaped(size_t slot) {
    if (slot >= slot_frame_.size()) return;
    const auto frame = std::exchange(slot_frame_[slot], std::nullopt);
    if (!frame) return;
    auto it = recs_.find(*frame);
    if (it == recs_.end()) return;
    Rec& r = it->second;
    if (r.pending) --r.pending;
    if (pool_) {
        uint64_t t[2] = {};
        const VkResult result = vkGetQueryPoolResults(device_, pool_, uint32_t(2 * slot), 2, sizeof t, t, sizeof t[0],
                                                       VK_QUERY_RESULT_64_BIT);
        if (result == VK_ERROR_DEVICE_LOST) {
            recs_.erase(it);
            qilin::host::check(result, "vkGetQueryPoolResults");
        }
        if (result == VK_SUCCESS) {
            const uint64_t d = ((t[1] & mask_) - (t[0] & mask_)) & mask_;
            const double ns = double(d) * period_ns_;
            const uint64_t room = std::numeric_limits<uint64_t>::max() - r.gpu_ns;
            r.gpu_ns += ns < double(room) ? uint64_t(ns) : room;
        }
    }
}

void FrameTiming::presented(uint64_t frame, uint64_t now_ns, const GameTimes& game) {
    if (!on()) return;
    Rec& r = rec(frame);
    r.presented = true;
    r.wall_ns = last_wall_ && now_ns > *last_wall_ ? now_ns - *last_wall_ : 0;
    r.game_ns = last_game_ && game.posted_ns > last_game_ ? game.posted_ns - last_game_ : 0;
    last_wall_ = now_ns;
    last_game_ = game.posted_ns;
    // (the flip before this present's: the game went on from its last present then)
    r.flip_ns = last_flip_ && game.flipped_ns > last_flip_ ? game.flipped_ns - last_flip_ : 0;
    if (game.flipped_ns) last_flip_ = game.flipped_ns;
    r.ahead_ns = game.ahead_ns, r.sync_ns = game.sync_ns, r.syncs = game.syncs;
    // Frames whose command buffers are all done (a slot is reused at most every few frames).
    for (auto it = recs_.begin(); it != recs_.end() && it->first <= frame && frame - it->first >= 4;) {
        if (it->second.pending) break;
        if (it->second.presented) finish(it->first, it->second);
        it = recs_.erase(it);
    }
}

void FrameTiming::write_csv(uint64_t frame, const Rec& r) {
    char row[320];
    const int length =
        std::snprintf(row, sizeof row, "%llu,%.3f,%.3f,%.3f,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%llu,%.3f\n", static_cast<unsigned long long>(frame),
                     double(r.wall_ns) / 1e6, double(r.game_ns) / 1e6, double(r.gpu_ns) / 1e6, r.submits,
                     double(r.replay_ns) / 1e6, double(r.present_ns) / 1e6, double(r.fence_ns) / 1e6,
                     double(r.ahead_ns) / 1e6, double(r.sync_ns) / 1e6, static_cast<unsigned long long>(r.syncs),
                     double(r.flip_ns) / 1e6);
    if (length > 0) csv_rows_.append(row, std::min(size_t(length), sizeof row - 1));
    if (frame % 64 != 0) return;
    if (csv_written_.valid()) {
        if (csv_written_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;  // (with the next ones)
        if (!csv_written_.get()) return close_csv(true);
    }
    const auto write = [](FILE* to, const std::string& rows) {
        return std::fwrite(rows.data(), 1, rows.size(), to) == rows.size() && std::fflush(to) == 0;
    };
    try {
        csv_written_ = std::async(std::launch::async, [write, to = csv_, rows = csv_rows_] { return write(to, rows); });
    } catch (const std::system_error&) {  // (no thread to be had)
        if (!write(csv_, csv_rows_)) return close_csv(true);
    }
    csv_rows_.clear();
}

void FrameTiming::close_csv(bool failed) {
    if (csv_written_.valid() && !csv_written_.get()) failed = true;
    if (csv_ && !failed && std::fwrite(csv_rows_.data(), 1, csv_rows_.size(), csv_) != csv_rows_.size()) failed = true;
    csv_rows_.clear();
    if (csv_ && std::fclose(std::exchange(csv_, nullptr)) != 0) failed = true;
    if (failed) qilin::host::note("render timing: can't write %s", csv_path_.c_str());
}

void FrameTiming::finish(uint64_t frame, const Rec& r) {
    if (live_) {
        const auto towards = [](double& mean, uint64_t ns) {
            const double ms = double(ns) / 1e6;
            mean = mean > 0 ? mean + (ms - mean) * 0.05 : ms;
        };
        towards(cost_.gpu_ms, r.gpu_ns);
        towards(cost_.replay_ms, r.replay_ns);
    }
    if (!on_) return;
    if (csv_) write_csv(frame, r);
    if (window_.empty()) window_first_ = frame;
    window_last_ = frame;
    window_.push_back(r);
    if (window_.size() >= kSummaryFrames) summary();
}

void FrameTiming::summary() {
    std::array<double, kSummaryFrames> scratch;
    auto col = [&](uint64_t Rec::* field, bool omit_missing = false) {
        size_t count = 0;
        for (const Rec& frame : window_) {
            const uint64_t ns = frame.*field;
            if (ns || !omit_missing) scratch[count++] = double(ns) / 1e6;
        }
        return spread(std::span(scratch).first(count));
    };
    std::string line;
    char buf[200];
    auto add = [&](const char* name, const Spread& s) {
        if (s.count)
            std::snprintf(buf, sizeof buf, "\n  %-8s mean %6.2f  p50 %6.2f  p95 %6.2f  p99 %6.2f  max %6.2f  sd %5.2f ms",
                          name, s.mean, s.p50, s.p95, s.p99, s.max, s.sd);
        else
            std::snprintf(buf, sizeof buf, "\n  %-8s no samples", name);
        line += buf;
    };
    add("wall", col(&Rec::wall_ns, true));
    add("game", col(&Rec::game_ns, true));
    add("gpu", col(&Rec::gpu_ns, true));
    add("replay", col(&Rec::replay_ns));
    add("present", col(&Rec::present_ns));
    add("fence", col(&Rec::fence_ns));
    add("ahead", col(&Rec::ahead_ns));
    add("sync", col(&Rec::sync_ns));
    add("flip", col(&Rec::flip_ns, true));
    double syncs = 0, submits = 0, jump = 0;
    size_t intervals = 0;
    for (size_t k = 0; k < window_.size(); ++k) {
        syncs += double(window_[k].syncs), submits += double(window_[k].submits);
        if (k && window_[k].wall_ns && window_[k - 1].wall_ns) {
            jump += std::fabs(double(window_[k].wall_ns) - double(window_[k - 1].wall_ns)) / 1e6;
            ++intervals;
        }
    }
    const double n = double(window_.size());
    qilin::host::note("render timing frames %llu-%llu: %.1f syncs, %.1f command buffers a frame; frame-to-frame change %.2f ms%s",
                 static_cast<unsigned long long>(window_first_), static_cast<unsigned long long>(window_last_), syncs / n,
                 submits / n, intervals ? jump / double(intervals) : 0.0, line.c_str());
    window_.clear();
}

PassTiming::PassTiming(const qilin::host::Gpu& gpu, size_t slots) {
    if (!qilin::rt::env_switch("TOAD_GPU_PASSES") || !gpu.device || !gpu.physical || !slots ||
        slots > std::numeric_limits<uint32_t>::max() / kMarks) return;
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physical, &n, families.data());
    const uint32_t bits = gpu.family < n ? families[gpu.family].timestampValidBits : 0;
    if (!bits) return;
    mask_ = bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << bits) - 1;
    period_ns_ = double(gpu.properties.limits.timestampPeriod);
    if (!std::isfinite(period_ns_) || period_ns_ <= 0) return;
    marks_.resize(slots);
    VkQueryPoolCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount = uint32_t(kMarks * slots);
    if (const VkResult result = vkCreateQueryPool(gpu.device, &ci, nullptr, &pool_); result != VK_SUCCESS) {
        pool_ = VK_NULL_HANDLE;
        if (result == VK_ERROR_DEVICE_LOST) qilin::host::check(result, "vkCreateQueryPool");
        return;
    }
    device_ = gpu.device;
}

PassTiming::~PassTiming() {
    if (pool_) vkDestroyQueryPool(device_, pool_, nullptr);
}

void PassTiming::begin(VkCommandBuffer cmd, size_t slot) {
    if (!on()) return;
    marks_[slot].clear();
    vkCmdResetQueryPool(cmd, pool_, uint32_t(kMarks * slot), kMarks);
    mark(cmd, slot, "between passes");
}

void PassTiming::mark(VkCommandBuffer cmd, size_t slot, std::string what) {
    if (!on()) return;
    auto& marks = marks_[slot];
    if (marks.size() >= kMarks) return;
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool_, uint32_t(kMarks * slot + marks.size()));
    marks.push_back(std::move(what));
}

void PassTiming::reaped(size_t slot) {
    if (!on() || marks_[slot].size() < 2) return;
    const auto& marks = marks_[slot];
    std::array<uint64_t, kMarks> t;
    const VkResult result = vkGetQueryPoolResults(device_, pool_, uint32_t(kMarks * slot), uint32_t(marks.size()),
                                                   marks.size() * sizeof t[0], t.data(), sizeof t[0], VK_QUERY_RESULT_64_BIT);
    if (result == VK_ERROR_DEVICE_LOST) qilin::host::check(result, "vkGetQueryPoolResults");
    if (result == VK_SUCCESS)
        for (size_t k = 0; k + 1 < marks.size(); ++k) {
            Sum& s = sums_[marks[k]];
            s.ns += double(((t[k + 1] & mask_) - (t[k] & mask_)) & mask_) * period_ns_;
            ++s.times;
        }
    marks_[slot].clear();
}

void PassTiming::presented() {
    if (!on() || ++presents_ < 256) return;
    std::vector<std::pair<std::string, Sum>> rows(sums_.begin(), sums_.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    double all = 0;
    for (const auto& row : rows) all += row.second.ns;
    qilin::host::note("gpu passes over %u presents: %.3f ms a frame", presents_, all / 1e6 / presents_);
    for (size_t k = 0; k < std::min<size_t>(rows.size(), 40); ++k)
        qilin::host::note("  %7.3f ms %6.1f times  %s", rows[k].second.ns / 1e6 / presents_,
                     double(rows[k].second.times) / presents_, rows[k].first.c_str());
    sums_.clear();
    presents_ = 0;
}

}  // namespace nx::render::detail
