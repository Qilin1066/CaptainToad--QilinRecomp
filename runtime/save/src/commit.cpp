// Save data committed in one step (commit.hpp): copy, flush to disk, rename, swap.
#include "nx/save/commit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <span>
#include <unordered_set>
#include <system_error>
#include <vector>

#include "nx/save/import.hpp"
#include "qilin/rt/file.hpp"
#include "save_tree.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace nx::save {

namespace fs = std::filesystem;

namespace {

fs::path tmp_folder(const fs::path& data) { return data / "save.tmp"; }
fs::path new_folder(const fs::path& data) { return data / "save.new"; }
fs::path old_folder(const fs::path& data) { return data / "save.old"; }
fs::path previous_working_folder(const fs::path& data) { return data / "save.work.previous"; }

std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return {s.begin(), s.end()};
}

bool directory_state(const fs::path& p, bool& present, std::string& error) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(p, ec);
    present = status.type() != fs::file_type::not_found;
    if (!present || fs::is_directory(status)) return true;
    error = "can't use " + utf8(p) + (ec ? ": " + ec.message() : ": not a directory");
    return false;
}

bool whole_save(const fs::path& folder) { return valid_save_file(folder / kSaveFile); }
// Its file is there and read, and isn't a whole save. (One that can't be read now may well be whole.)
bool damaged_save(const fs::path& folder) {
    const auto issue = check_save_file(folder / kSaveFile).issue;
    return issue != SaveIssue::none && issue != SaveIssue::missing && issue != SaveIssue::unreadable;
}

struct RecoveryFolders {
    fs::path committed, next, old, temporary;
    bool has_committed = false, has_next = false, has_old = false, has_temporary = false;
    // save.new is always complete when this program makes it, but a data folder copied or synchronised only in part, or
    // a failing disk, can hold half of one: it doesn't take the place of a whole save.
    bool next_broken = false;
    // The committed save came to harm (a power cut before the disk had all of it) and the one before is still there.
    bool old_wanted = false;

    bool inspect(std::string& error) {
        if (!directory_state(committed, has_committed, error) || !directory_state(next, has_next, error) ||
            !directory_state(old, has_old, error) || !directory_state(temporary, has_temporary, error)) return false;
        next_broken = has_next && (damaged_save(next) || check_save_file(next / kSaveFile).issue == SaveIssue::missing) &&
                      ((has_committed && whole_save(committed)) || (has_old && whole_save(old)));
        old_wanted = has_old && has_committed && (!has_next || next_broken) && damaged_save(committed) && whole_save(old);
        return true;
    }

    RecoveryPreview::Action action() const {
        if (has_next && !next_broken) return RecoveryPreview::Action::promote_next;
        if (!has_committed && has_old) return RecoveryPreview::Action::restore_old;
        return RecoveryPreview::Action::none;
    }
};

RecoveryFolders recovery_folders(const fs::path& data) {
    return {save_folder(data), new_folder(data), old_folder(data), tmp_folder(data)};
}

// A folder's entries (files made in it, names changed), to the disk. On Windows the moves are written through
// instead (move()), and NTFS journals the rest.
bool sync_folder(const fs::path& p, std::error_code& error) {
    error.clear();
#ifdef _WIN32
    (void)p;
    return true;
#else
    const auto folder = p.empty() ? fs::path(".") : p;
    int fd;
    do { fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        error = {errno, std::generic_category()};
        return false;
    }
    if (!qilin::rt::sync_descriptor(fd)) {
        const int code = errno;
        // Some mobile or removable filesystems don't implement directory fsync.
        if (code != EINVAL && code != EOPNOTSUPP && code != ENOTSUP)
            error = {code ? code : EIO, std::generic_category()};
    }
    ::close(fd);
    return !error;
#endif
}

bool equal_files(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const auto size = fs::file_size(a, ec);
    if (ec || fs::file_size(b, ec) != size || ec) return false;
    std::ifstream left(a, std::ios::binary), right(b, std::ios::binary);
    if (!left || !right) return false;
    std::array<char, 16384> left_bytes, right_bytes;
    for (auto remaining = size; remaining;) {
        const auto count = std::min<uintmax_t>(remaining, left_bytes.size());
        if (!left.read(left_bytes.data(), std::streamsize(count)) ||
            !right.read(right_bytes.data(), std::streamsize(count)) ||
            !std::equal(left_bytes.data(), left_bytes.data() + count, right_bytes.data())) return false;
        remaining -= count;
    }
    return left.peek() == std::char_traits<char>::eof() && !left.bad() &&
           right.peek() == std::char_traits<char>::eof() && !right.bad();
}

}  // namespace

namespace detail {

bool remove_folder(const fs::path& p, std::string& error) {
    std::error_code ec;
    fs::remove_all(p, ec);
#ifdef _WIN32
    // As move_folder: a file in it held for a moment by a scanner or the indexer, tried again for up to two seconds.
    for (int tries = 0; ec && tries < 200 &&
                        (ec == std::errc::permission_denied || ec == std::errc::device_or_resource_busy ||
                         ec.value() == int(ERROR_SHARING_VIOLATION) || ec.value() == int(ERROR_LOCK_VIOLATION));
         ++tries) {
        Sleep(10);
        ec.clear();
        fs::remove_all(p, ec);
    }
#endif
    if (!ec) return true;
    error = "can't remove " + utf8(p) + ": " + ec.message();
    return false;
}

bool move_folder(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    if (fs::symlink_status(to, ec).type() != fs::file_type::not_found) {
        error = "can't rename " + utf8(from) + " to " + utf8(to) +
                (ec ? ": " + ec.message() : ": destination already exists");
        return false;
    }
#ifdef _WIN32
    // Retry a short-lived sharing violation while a scanner or sync client reads the files.
    for (int tries = 0;; ++tries) {
        qilin::rt::rename_exclusive(from, to, ec);
        if (!ec) break;
        const DWORD code = static_cast<DWORD>(ec.value());
        if (tries == 200 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION)) {
            error = "can't rename " + utf8(from) + " to " + utf8(to) + ": " + ec.message();
            return false;
        }
        Sleep(10);
    }
#else
    qilin::rt::rename_exclusive(from, to, ec);
    if (ec) {
        error = "can't rename " + utf8(from) + " to " + utf8(to) + ": " + ec.message();
        return false;
    }
    // The move has already happened, so a sync error must not send callers down the rename-failure path.
    if (!sync_folder(to.parent_path(), ec))
        std::fprintf(stderr, "save: could not flush %s after moving the folder (%s)\n",
                     utf8(to.parent_path()).c_str(), ec.message().c_str());
#endif
    return true;
}

bool copy_file(const fs::path& from, const fs::path& to, std::span<char> buffer, bool durable, std::string& error) {
    std::error_code ec;
    const auto size = fs::file_size(from, ec);
    if (ec) {
        error = "can't size " + utf8(from) + ": " + ec.message();
        return false;
    }
    const auto modified = fs::last_write_time(from, ec);
    if (ec) {
        error = "can't inspect " + utf8(from) + ": " + ec.message();
        return false;
    }
    // (Waited for as in move_folder: at once, the game's save wasn't kept, or at its start not found, for the sake of a
    // few milliseconds.)
    FILE* in = qilin::rt::open_held_file(from, "rb");
    if (!in) {
        error = "can't read " + utf8(from);
        return false;
    }
    FILE* out = qilin::rt::open_file(to, "wbx");
    if (!out) {
        std::fclose(in);
        error = "can't create " + utf8(to);
        return false;
    }
    bool ok = true;
    for (auto remaining = size; ok && remaining;) {
        const auto n = static_cast<size_t>(std::min<uintmax_t>(remaining, buffer.size()));
        ok = std::fread(buffer.data(), 1, n, in) == n && std::fwrite(buffer.data(), 1, n, out) == n;
        remaining -= n;
    }
    ok = ok && std::fgetc(in) == EOF && !std::ferror(in);
    const bool changed = fs::last_write_time(from, ec) != modified || ec;
    ok = ok && !changed;
    ok = ok && (durable ? qilin::rt::sync_file(out) : std::fflush(out) == 0);
    ok = std::fclose(in) == 0 && ok;
    ok = std::fclose(out) == 0 && ok;
    if (changed) error = utf8(from) + " changed during the copy";
    else if (!ok) error = "can't copy " + utf8(from) + " to " + utf8(to);
    return ok;
}

// The regular files under `from` into `to` (made here), the folders between too. `durable`: each file and folder
// flushed to the disk, and `stop` asked after each file.
Copied copy_tree(const fs::path& from, const fs::path& to, bool durable, std::string& error, const StopAt& stop) {
    std::error_code ec;
    fs::create_directories(to, ec);
    if (ec) {
        error = "can't make " + utf8(to) + ": " + ec.message();
        return Copied::failed;
    }
    std::vector<fs::path> folders{to};
    std::array<char, 65536> buffer;
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        const fs::path target = to / it->path().lexically_relative(from);
        const fs::file_status status = it->symlink_status(fec);
        if (fec) {
            error = "can't inspect " + utf8(it->path()) + ": " + fec.message();
            return Copied::failed;
        }
        if (fs::is_directory(status)) {
            fs::create_directories(target, fec);
            if (fec) {
                error = "can't make " + utf8(target) + ": " + fec.message();
                return Copied::failed;
            }
            if (durable) folders.push_back(target);
        } else if (fs::is_regular_file(status)) {
            if (!copy_file(it->path(), target, buffer, durable, error)) return Copied::failed;
            if (durable && stop && !stop(Step::copied_file)) return Copied::stopped;
        }
    }
    if (ec) {
        error = "can't read " + utf8(from) + ": " + ec.message();
        return Copied::failed;
    }
    // Publish directory entries from the leaves up to the root.
    if (durable)
        for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
            if (sync_folder(*it, ec)) continue;
            error = "can't flush " + utf8(*it) + ": " + ec.message();
            return Copied::failed;
        }
    return Copied::ok;
}

bool equal_trees(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(b, ec))) return false;
    std::unordered_set<fs::path> entries;
    for (fs::recursive_directory_iterator it(a, ec), end; !ec && it != end; it.increment(ec)) {
        const auto type = it->symlink_status(ec).type();
        if (ec) return false;
        const fs::path relative = it->path().lexically_relative(a);
        const fs::path matching = b / relative;
        if (fs::symlink_status(matching, ec).type() != type || ec) return false;
        if (type != fs::file_type::directory &&
            (type != fs::file_type::regular || !equal_files(it->path(), matching))) return false;
        entries.insert(relative);
    }
    if (ec) return false;
    for (fs::recursive_directory_iterator it(b, ec), end; !ec && it != end; it.increment(ec)) {
        if (entries.erase(it->path().lexically_relative(b)) == 0) return false;
    }
    return !ec && entries.empty();
}

bool publish_prepared(const fs::path& data, const fs::path& prepared, std::string& error, const StopAt& stop) {
    if (!move_folder(prepared, new_folder(data), error)) {
        std::string ignored;
        remove_folder(prepared, ignored);
        return false;
    }
    if (stop && !stop(Step::complete)) return false;
    std::string late;
    if (recover(data, late, stop)) return true;
    if (late.empty()) return false;
    error = "committed, but not yet in place (" + late + "); the next mount or start puts it there";
    return true;
}

}  // namespace detail

using detail::Copied;
using detail::copy_tree;
using detail::move_folder;
using detail::remove_folder;

fs::path working_folder(const fs::path& data) { return data / "save.work"; }

RecoveryPreview preview_recovery(const fs::path& data) {
    auto folders = recovery_folders(data);
    RecoveryPreview preview;
    if (!folders.inspect(preview.error)) {
        preview.action = RecoveryPreview::Action::blocked;
        return preview;
    }
    preview.action = folders.action();
    preview.temporary_copy = folders.has_temporary;
    preview.previous_copy = folders.has_old;
    if (preview.action == RecoveryPreview::Action::promote_next) preview.source = folders.next;
    if (preview.action == RecoveryPreview::Action::restore_old) preview.source = folders.old;
    return preview;
}

bool recover(const fs::path& data, std::string& error, const StopAt& stop) {
    error.clear();
    auto folders = recovery_folders(data);
    if (!folders.inspect(error)) return false;
    // A copy that never became save.new: the commit it belonged to didn't happen.
    if (folders.has_temporary && !remove_folder(folders.temporary, error)) return false;
    if (folders.next_broken) {
        std::fprintf(stderr, "save: %s is not a whole save: the one there before stays\n", utf8(folders.next).c_str());
        if (!remove_folder(folders.next, error)) return false;
    }
    if (folders.action() == RecoveryPreview::Action::promote_next) {
        // Complete: finish the swap.
        if (folders.has_committed) {
            if (!remove_folder(folders.old, error) || !move_folder(folders.committed, folders.old, error)) return false;
            if (stop && !stop(Step::old_aside)) return false;
        }
        if (!move_folder(folders.next, folders.committed, error)) return false;
        if (stop && !stop(Step::new_in_place)) return false;
    } else if (folders.action() == RecoveryPreview::Action::restore_old) {
        // Only the save before (a swap that lost save.new some other way): it's the committed one.
        if (!move_folder(folders.old, folders.committed, error)) return false;
    }
    if (folders.old_wanted) return true;  // (at_startup puts it in place, and keeps the damaged one as a backup)
    std::string ignored;  // save.old left behind is harmless: the next recover removes it
    remove_folder(folders.old, ignored);
    return true;
}

namespace {

bool recover_working(const fs::path& data, std::string& error) {
    const auto work = working_folder(data), previous = previous_working_folder(data);
    bool present = false;
    if (!directory_state(work, present, error)) return false;
    if (present) return true;
    bool have_previous = false;
    if (!directory_state(previous, have_previous, error)) return false;
    return !have_previous || move_folder(previous, work, error);
}

}  // namespace

bool open_working(const fs::path& data, std::string& error) {
    if (!recover(data, error) || !recover_working(data, error)) return false;
    const fs::path committed = save_folder(data), work = working_folder(data);
    std::error_code ec;
    fs::create_directories(committed, ec);
    if (ec) {
        error = "can't make " + utf8(committed) + ": " + ec.message();
        return false;
    }
    const fs::path tmp = tmp_folder(data), previous = previous_working_folder(data);
    bool present = false;
    if (!directory_state(work, present, error)) return false;
    bool have_previous = false;
    if (present && !directory_state(previous, have_previous, error)) return false;
    std::string ignored;
    if (copy_tree(committed, tmp, false, error, {}) != Copied::ok ||
        (have_previous && !remove_folder(previous, error)) ||
        (present && !move_folder(work, previous, error))) {
        remove_folder(tmp, ignored);
        return false;
    }
    if (!move_folder(tmp, work, error)) {
        if (present && !move_folder(previous, work, ignored))
            error += " (the previous working copy is at " + utf8(previous) + ")";
        remove_folder(tmp, ignored);
        return false;
    }
    if (present) remove_folder(previous, ignored);
    return true;
}

static std::atomic<Trouble> g_trouble{Trouble::none};

void tell(Trouble trouble) { g_trouble.store(trouble); }
Trouble take_trouble() { return g_trouble.exchange(Trouble::none); }

void tell_not_saved(const fs::path& data) {
    std::error_code ec;
    const auto space = fs::space(data, ec);
    tell(!ec && space.available < (4u << 20) ? Trouble::disk_full : Trouble::not_saved);
}

static bool commit_now(const fs::path& data, std::string& error, const StopAt& stop) {
    // A commit before this one cut short: finished (or dropped) first, so save.new is free.
    if (!recover(data, error) || !recover_working(data, error)) return false;
    const fs::path work = working_folder(data), tmp = tmp_folder(data);
    bool has_work = false;
    if (!directory_state(work, has_work, error)) return false;
    if (!has_work) {
        error = "no working copy in " + utf8(work);
        return false;
    }
    switch (copy_tree(work, tmp, true, error, stop)) {
    case Copied::ok: break;
    case Copied::stopped: return false;
    case Copied::failed: {
        std::string ignored;
        remove_folder(tmp, ignored);
        return false;
    }
    }
    if (stop && !stop(Step::copied)) return false;
    if (damaged_save(tmp) && whole_save(save_folder(data))) {
        std::string ignored;
        remove_folder(tmp, ignored);
        error = "what the game wrote is not a whole save: the one there stays";
        return false;
    }
    return detail::publish_prepared(data, tmp, error, stop);
}

bool commit(const fs::path& data, std::string& error, const StopAt& stop) {
    error.clear();
    const bool kept = commit_now(data, error, stop);
    if (!kept && !error.empty()) tell_not_saved(data);  // (without a reason `stop` ended it)
    return kept;
}

}  // namespace nx::save
