// "Save crash report" (crash_report.hpp).
#include "crash_report.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <compare>
#include <cstdint>
#include <optional>
#include <ctime>
#include <fstream>

#include "kit_text.hpp"
#include "platform.hpp"
#include "process.hpp"
#include "profile_redaction.hpp"

namespace qilin::launcher {
namespace fs = std::filesystem;

namespace {

// Keep the last MiB of each launcher log. Captures allow longer excerpts.
std::expected<bool, std::string> stage_log(const fs::path& source, const fs::path& stage,
                                           const ProfileRedaction& privacy, std::streamoff limit = 1 << 20) {
    std::error_code ec;
    const auto status = fs::symlink_status(long_path(source), ec);
    if (ec == std::errc::no_such_file_or_directory) return false;
    if (ec) return std::unexpected("Can't check " + show(source.filename()) + ": " + ec.message());
    if (!fs::is_regular_file(status)) return false;
    std::ifstream in(long_path(source), std::ios::binary | std::ios::ate);
    if (!in) return std::unexpected("Can't read " + show(source.filename()));
    const std::streamoff size = in.tellg();
    if (size < 0) return std::unexpected("Can't read " + show(source.filename()));
    const std::streamoff count = std::min(size, limit + static_cast<std::streamoff>(privacy.lookbehind()));
    std::string tail(static_cast<std::size_t>(count), '\0');
    if (!in.seekg(size - count) || !in.read(tail.data(), count)) return std::unexpected("Can't read " + show(source.filename()));
    privacy.redact(tail);
    size_t start = tail.size() > static_cast<std::size_t>(limit) ? tail.size() - static_cast<std::size_t>(limit) : 0;
    if (size > limit)
        for (int bytes = 0; bytes < 3 && start < tail.size() && (static_cast<unsigned char>(tail[start]) & 0xc0) == 0x80; ++bytes) ++start;
    const auto saved = write_file(long_path(stage / source.filename()), std::string_view(tail).substr(start));
    if (!saved) return std::unexpected(saved.error());
    return size > limit;
}

bool capture_timestamp(std::string_view stem) {
    if (stem.size() != 15 || stem[8] != '-') return false;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        if (i != 8 && (stem[i] < '0' || stem[i] > '9')) return false;
    }
    const auto number = [&](std::size_t offset, std::size_t count) {
        int value = 0;
        while (count-- > 0) value = value * 10 + (stem[offset++] - '0');
        return value;
    };
    const auto year = std::chrono::year(number(0, 4));
    const auto month = std::chrono::month(static_cast<unsigned>(number(4, 2)));
    const auto day = std::chrono::day(static_cast<unsigned>(number(6, 2)));
    return (year / month / day).ok() && year != std::chrono::year(0) &&
           number(9, 2) < 24 && number(11, 2) < 60 && number(13, 2) < 60;
}

// A capture's place in time: its second, then the host's tick and serial after it
// (capture-<date>-<time>-<process>-<tick>-<serial>), as numbers. The process is a final tie-breaker.
struct CaptureOrder {
    std::string second;
    std::uint64_t tick = 0, serial = 0, process = 0;
    auto operator<=>(const CaptureOrder&) const = default;
};

std::optional<CaptureOrder> capture_order(std::string_view stamp) {
    const auto second = stamp.substr(0, 15);
    if (!capture_timestamp(second)) return std::nullopt;
    CaptureOrder order{std::string(second)};
    stamp.remove_prefix(15);
    if (stamp.empty()) return order;  // older captures named only by their timestamp
    for (auto* value : {&order.process, &order.tick, &order.serial}) {
        if (!stamp.starts_with('-')) return std::nullopt;
        stamp.remove_prefix(1);
        if (stamp.empty()) return std::nullopt;
        const auto [end, error] = std::from_chars(stamp.data(), stamp.data() + stamp.size(), *value);
        if (error != std::errc{}) return std::nullopt;
        stamp.remove_prefix(static_cast<std::size_t>(end - stamp.data()));
    }
    return stamp.empty() ? std::optional{order} : std::nullopt;
}

bool capture_piece(const fs::path& name) {
    return name == "trace.txt" || name.extension() == ".png" || name.extension() == ".pam";
}

// Captures made by older runners can contain unredacted copies of the run logs.
std::expected<void, std::string> stage_capture_archive(const fs::path& archive, const fs::path& target,
                                                       const ProfileRedaction& privacy) {
    const fs::path scratch = target.parent_path().parent_path();
    const fs::path source = scratch / "original.tar";
    const fs::path unpacked = scratch / "capture-original";
    const fs::path redacted = scratch / "capture-redacted";
    const fs::path packed = scratch / "capture.tar";
    std::error_code ec;
    fs::copy_file(archive, long_path(source), ec);
    if (!ec) fs::create_directory(long_path(unpacked), ec);
    if (!ec) fs::create_directory(long_path(redacted), ec);
    if (ec) return std::unexpected(ec.message());
    if (const auto result = unpack(source, unpacked, scratch / "capture-unpack.log"); !result) return result;
    const fs::path root = long_path(unpacked);
    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator it(root, ec); !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) break;
        if (!fs::is_regular_file(status)) continue;
        const fs::path relative = it->path().lexically_relative(root);
        const auto extension = relative.extension();
        const bool text = extension == ".txt" || extension == ".log" || extension == ".ini";
        if (!text && !capture_piece(relative.filename())) continue;
        const fs::path destination = redacted / relative;
        fs::create_directories(long_path(destination.parent_path()), ec);
        if (ec) break;
        if (text) {
            if (const auto result = stage_log(it->path(), destination.parent_path(), privacy, 16 << 20); !result)
                return std::unexpected(result.error());
        } else {
            fs::copy_file(it->path(), long_path(destination), ec);
        }
        if (ec) break;
    }
    if (ec) return std::unexpected(ec.message());
    if (const auto result = pack_staged(packed, redacted); !result) return result;
    fs::rename(long_path(packed), long_path(target), ec);
    if (ec) return std::unexpected(ec.message());
    return {};
}

std::expected<void, std::string> stage_capture(const fs::path& captures, const fs::path& stage,
                                               const ProfileRedaction& privacy) {
    fs::path latest;
    std::optional<CaptureOrder> latest_time;
    bool latest_archive = false;
    std::error_code ec;
    const auto root = fs::symlink_status(long_path(captures), ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::is_directory(root))) return {};
    if (ec) return std::unexpected("Can't check F9 captures: " + ec.message());
    const fs::directory_iterator end;
    for (fs::directory_iterator it(long_path(captures), ec); !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        std::error_code item_error;
        const auto status = entry.symlink_status(item_error);
        if (item_error) continue;  // A capture can disappear while the launcher is scanning.
        const bool archive = fs::is_regular_file(status) && entry.path().extension() == ".tar";
        if (!archive && !fs::is_directory(status)) continue;
        std::string stamp = show(archive ? entry.path().stem() : entry.path().filename());
        if (stamp.starts_with("capture-")) stamp.erase(0, 8);
        // A directory beside its TAR means the runtime did not finish packing it.
        const auto order = capture_order(stamp);
        if (!order || (latest_time && (*order < *latest_time ||
                                      (*order == *latest_time && (archive || !latest_archive))))) continue;
        if (archive) {
            const auto size = entry.file_size(item_error);
            if (item_error || size == 0) continue;
        } else {
            bool has_capture = false;
            for (auto part = fs::directory_iterator(entry.path(), item_error); !item_error && part != end; part.increment(item_error)) {
                if (capture_piece(part->path().filename()) && fs::is_regular_file(part->symlink_status(item_error))) {
                    has_capture = true;
                    break;
                }
            }
            if (!has_capture) continue;
        }
        latest = entry.path();
        latest_time = order;
        latest_archive = archive;
    }
    if (ec) return std::unexpected("Can't read F9 captures: " + ec.message());
    if (latest.empty()) return {};
    if (latest_archive) {
        if (privacy.active()) return stage_capture_archive(latest, stage / latest.filename(), privacy);
        fs::copy_file(latest, long_path(stage / latest.filename()), ec);
    } else {
        // A crash can stop F9 before the renderer packs its trace and frames.
        const fs::path target = long_path(stage / latest.filename());
        fs::create_directory(target, ec);
        if (ec) return std::unexpected("Can't stage the F9 capture: " + ec.message());
        std::string skipped;
        for (fs::directory_iterator it(latest, ec); !ec && it != end; it.increment(ec)) {
            const fs::path name = it->path().filename();
            if (!capture_piece(name)) continue;
            std::error_code item_error;
            const auto status = it->symlink_status(item_error);
            if (!item_error && fs::is_regular_file(status)) {
                if (privacy.active() && name == "trace.txt") {
                    if (const auto result = stage_log(it->path(), target, privacy, 16 << 20); !result && skipped.empty())
                        skipped = result.error();
                } else {
                    fs::copy_file(it->path(), target / name, item_error);
                }
            }
            if (item_error && skipped.empty()) skipped = show(name) + ": " + item_error.message();
        }
        if (!skipped.empty() && !ec) return std::unexpected("Can't stage part of the F9 capture: " + skipped);
    }
    if (ec) return std::unexpected("Can't stage the F9 capture: " + ec.message());
    return {};
}

struct ReportStage {
    fs::path directory;
    ~ReportStage() {
        std::error_code ec;
        fs::remove_all(long_path(directory), ec);
    }
};

}  // namespace

fs::path crash_captures_folder(const Kit& kit) {
    if (kit.crash_captures.empty()) return {};
    return kit.user / from_utf8(kit.crash_captures);
}

std::expected<fs::path, std::string> save_crash_report(const Kit& kit, unsigned long exit_code) {
    const fs::path captures = crash_captures_folder(kit);
    std::error_code ec;
    const fs::path reports = fs::absolute(kit.work / "crash-reports", ec);
    if (ec) return std::unexpected("Can't find the report folder: " + ec.message());
    fs::create_directories(long_path(reports), ec);
    if (ec) return std::unexpected("Can't create the report folder: " + ec.message());
    // crash-<YYYYMMDD-HHMMSS> in local time, as the game names its captures (a
    // name the player can read and sort), and -2, -3... for another in the same second.
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    const bool have_time = localtime_s(&local, &now) == 0;
#else
    const bool have_time = localtime_r(&now, &local) != nullptr;
#endif
    char when[32] = "unknown-time";
    if (have_time) std::strftime(when, sizeof when, "%Y%m%d-%H%M%S", &local);
    // Private staging is independent of the final name. A reporter can
    // finish packing while another one publishes and removes its staging.
    static std::atomic<unsigned> serial{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path stage;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto candidate = reports / (".qilin-report-" + std::to_string(tick) + "-" +
                                          std::to_string(serial.fetch_add(1, std::memory_order_relaxed)) + ".tmp");
        if (fs::create_directory(long_path(candidate), ec)) {
            stage = candidate;
            break;
        }
        if (ec && ec != std::errc::file_exists) return std::unexpected("Can't create a staging folder: " + ec.message());
    }
    if (stage.empty()) return std::unexpected("Can't reserve a staging folder for the report.");
    const ReportStage cleanup{stage};
    const fs::path contents = stage / "contents";
    fs::create_directory(long_path(contents), ec);
    if (ec) return std::unexpected("Can't create a staging folder: " + ec.message());

    const auto fingerprint = sha256_file(long_path(kit.game_exe()));
    const ProfileRedaction privacy;
    std::string metadata = "Game: " + kit.title + "\nBuild: " + kit.wanted() + "\nKit version: " + kit.version +
                                 "\nHost: " + release_asset_suffix() + "\nArchitecture: " + host_architecture() +
                                 "\nRunner SHA-256: " + (fingerprint ? *fingerprint : "unavailable") +
                                 "\nExit: " + describe_exit(exit_code) + "\n";
    for (const auto& log : {kit.run_log(), kit.run_errors(), kit.build_log()}) {
        const auto copied = stage_log(log, contents, privacy);
        if (!copied) metadata += "Log unavailable: " + copied.error() + "\n";
        else if (*copied) metadata += "Log tail: " + show(log.filename()) + " (last 1 MiB)\n";
    }
    if (!captures.empty()) {
        if (const auto copied = stage_capture(captures, contents, privacy); !copied)
            metadata += "Capture incomplete: " + copied.error() + "\n";
    }
    privacy.redact(metadata);
    if (const auto saved = write_file(long_path(contents / "report.txt"), metadata); !saved) return std::unexpected(saved.error());

    const fs::path temporary = stage / "report.tar.gz";
    if (const auto packed = pack_staged(temporary, contents); !packed) return std::unexpected("Can't pack the report: " + packed.error());
    for (int n = 1; n <= 100; ++n) {
        const auto name = "crash-" + std::string(when) + (n > 1 ? "-" + std::to_string(n) : std::string());
        const fs::path archive = reports / (name + ".tar.gz");
        const auto published = publish_new_file(long_path(temporary), long_path(archive));
        if (!published) return std::unexpected("Can't save the report: " + published.error());
        if (*published) return archive;
    }
    return std::unexpected("Can't reserve a name for another report from this second.");
}

}  // namespace qilin::launcher
