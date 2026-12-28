// Save data committed in one step (commit.hpp): copy, flush to disk, rename, swap.
#include "nx/save/commit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <span>
#include <unordered_set>
#include <system_error>
#include <vector>

#include "nx/save/import.hpp"
#include "qilin/path.hpp"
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

std::string utf8(const fs::path& p) { return qilin::utf8_path(p); }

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

    bool inspect(std::string& error) {
        if (!directory_state(committed, has_committed, error) || !directory_state(next, has_next, error) ||
            !directory_state(old, has_old, error) || !directory_state(temporary, has_temporary, error)) return false;
        if (!has_next) return true;
        const fs::path pending = next / kSaveFile;
        const SaveIssue issue = check_save_file(pending).issue;
        if (issue == SaveIssue::unreadable) {
            error = "can't read " + utf8(pending);
            return false;
        }
        next_broken = issue != SaveIssue::none && ((has_committed && whole_save(committed)) || (has_old && whole_save(old)));
        return true;
    }
    // save.old is the only whole save: the committed one came to harm (a power cut before the disk had all of it, a
    // folder copied only in part).
    bool old_wanted() const { return whole_save(old) && !whole_save(committed); }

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

// Whether something under `p` was protected against writing, and isn't any more: on Windows the read-only attribute of
// a file (a save copied from a CD or out of an archive keeps it) stops its removal; elsewhere a folder's does its files'.
static bool allow_removal(const fs::path& p) {
    bool changed = false;
    const auto allow = [&](const fs::path& entry) {
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(entry, ec);
        if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status))) return;
#ifdef _WIN32
        constexpr auto needed = fs::perms::owner_write;
#else
        if (!fs::is_directory(status)) return;
        constexpr auto needed = fs::perms::owner_all;
#endif
        if ((status.permissions() & needed) == needed) return;
        fs::permissions(entry, needed, fs::perm_options::add, ec);
        changed |= !ec;
    };
    allow(p);
    std::error_code ec;
    // (Each folder is opened up before the walk goes into it.)
    for (fs::recursive_directory_iterator it(p, ec), end; !ec && it != end;) {
        allow(it->path());
        it.increment(ec);
    }
    return changed;
}

bool remove_folder(const fs::path& p, std::string& error) {
    std::error_code ec;
    fs::remove_all(p, ec);
    if (ec && allow_removal(p)) {
        ec.clear();
        fs::remove_all(p, ec);
    }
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

std::atomic<int64_t> room_for_test{-1};

// fwrite, on a disk with only so much room left where a test says so.
static bool put(const char* data, size_t n, FILE* out) {
    size_t fits = n;
    if (const int64_t room = room_for_test.load(std::memory_order_relaxed); room >= 0) {
        fits = size_t(std::min<uint64_t>(n, uint64_t(room)));
        room_for_test.store(room - int64_t(fits), std::memory_order_relaxed);
    }
    if (std::fwrite(data, 1, fits, out) != fits) return false;
    if (fits < n) errno = ENOSPC;
    return fits == n;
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
    int reason = 0;  // errno of the first step that failed: a full disk must be told from a broken one
    const auto step = [&](bool done) {
        if (ok && !done) reason = errno;
        ok = ok && done;
    };
    errno = 0;
    for (auto remaining = size; ok && remaining;) {
        const auto n = static_cast<size_t>(std::min<uintmax_t>(remaining, buffer.size()));
        step(std::fread(buffer.data(), 1, n, in) == n && put(buffer.data(), n, out));
        remaining -= n;
    }
    ok = ok && std::fgetc(in) == EOF && !std::ferror(in);
    const bool changed = fs::last_write_time(from, ec) != modified || ec;
    ok = ok && !changed;
    if (ok) step(durable ? qilin::rt::sync_file(out) : std::fflush(out) == 0);
    std::fclose(in);
    step(std::fclose(out) == 0);
    if (changed) error = utf8(from) + " changed during the copy";
    else if (!ok) error = "can't copy " + utf8(from) + " to " + utf8(to) + (reason ? ": " + std::string(std::strerror(reason)) : "");
    // The time the game wrote it stays with it: backups and imports all showed the time of their copying, so the one
    // from before a mishap couldn't be told by its date.
    if (ok) fs::last_write_time(to, modified, ec);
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

namespace {

fs::path unread_file(const fs::path& data) { return data / "save-unread.txt"; }

// The folder of the data folder's a line names; empty: none, or not a backup's name (a file changed by hand).
fs::path named_backup(const fs::path& data, std::string_view text, std::string_view key) {
    const size_t at = text.find(key);
    if (at == text.npos || (at && text[at - 1] != '\n')) return {};
    text.remove_prefix(at + key.size());
    text = text.substr(0, text.find_first_of("\r\n"));
    if (!text.starts_with("save-backup-") || text.find_first_of("/\\:") != text.npos) return {};
    std::error_code ec;
    try {
        const fs::path folder = data / qilin::native_path(std::string(text));
        return fs::is_directory(fs::symlink_status(folder, ec)) ? folder : fs::path{};
    } catch (const std::runtime_error&) {
        return {};
    }
}

bool write_unread(const fs::path& data, const Unread& now, std::string& error) {
    std::error_code ec;
    if (now.aside.empty() && now.apart.empty()) {
        if (!fs::remove(unread_file(data), ec) && ec) error = "can't remove " + utf8(unread_file(data)) + ": " + ec.message();
        return !ec;
    }
    std::string text;
    if (!now.aside.empty()) text += "aside=" + utf8(now.aside.filename()) + "\n";
    if (!now.apart.empty()) text += "apart=" + utf8(now.apart.filename()) + "\n";
    if (qilin::rt::write_file_atomically(unread_file(data), text, &ec)) return true;
    error = "can't write " + utf8(unread_file(data)) + ": " + ec.message();
    return false;
}

// The new save, kept apart, into its place, the old one put aside. False: it stays apart, which is no fault: it is read
// and kept there. (Whatever step it is cut off at, the next recover goes on from there.)
bool put_in_place(const fs::path& data, const StopAt& stop) {
    Unread now = unread(data);
    if (now.apart.empty()) return true;
    const SaveIssue issue = check_save_file(now.apart / kSaveFile).issue;
    // Keep the recovery marker if the newer save cannot be read yet.
    if (issue == SaveIssue::unreadable) return false;
    const fs::path committed = save_folder(data);
    std::error_code ec;
    std::string error;
    if (issue != SaveIssue::none && whole_save(committed)) {  // (the folder copied only in part, since)
        now.apart.clear();
        return write_unread(data, now, error);
    }
    if (fs::exists(fs::symlink_status(committed, ec)) && !(fs::is_empty(committed, ec) && !ec && fs::remove(committed, ec))) {
        fs::path aside;
        if (!detail::set_aside(data, committed, error, &aside)) {
            std::fprintf(stderr, "save: %s can't be moved (%s): the save is in %s\n", utf8(committed).c_str(), error.c_str(),
                         utf8(now.apart).c_str());
            return false;
        }
        std::fprintf(stderr, "save: the one that couldn't be read is kept in %s\n", utf8(aside).c_str());
        now.aside = aside;
        (void)write_unread(data, now, error);  // (not written, its name is only not said at the next start)
    }
    if (stop && !stop(Step::old_aside)) return false;
    if (!move_folder(now.apart, committed, error)) {
        std::fprintf(stderr, "save: %s\n", error.c_str());
        return false;
    }
    if (stop && !stop(Step::new_in_place)) return true;
    now.apart.clear();
    (void)write_unread(data, now, error);  // (a name with no folder counts for nothing)
    return true;
}

// The prepared copy becomes the save, the one in save/ kept whole. `only`: the one copy there is; it isn't removed if that fails.
bool publish_beside_unread(const fs::path& data, const fs::path& prepared, std::string& error, const StopAt& stop, bool only = false) {
    std::string ignored;
    Unread now = unread(data);
    const fs::path before = now.apart;
    now.apart = detail::next_backup(data, error, "new");
    if (now.apart.empty() || !move_folder(prepared, now.apart, error)) {
        if (!only) remove_folder(prepared, ignored);
        return false;
    }
    if (!write_unread(data, now, error)) {
        if (only) move_folder(now.apart, prepared, ignored);
        else remove_folder(now.apart, ignored);
        return false;
    }
    if (stop && !stop(Step::complete)) return false;
    if (!before.empty()) remove_folder(before, ignored);
    (void)put_in_place(data, stop);
    return true;
}

}  // namespace

Unread unread(const fs::path& data) {
    std::error_code ec;
    std::string text;
    if (!fs::is_regular_file(fs::symlink_status(unread_file(data), ec))) return {};
    if (FILE* const f = qilin::rt::open_held_file(unread_file(data), "rb")) {
        char part[1024];
        text.assign(part, std::fread(part, 1, sizeof part, f));
        std::fclose(f);
    }
    return {named_backup(data, text, "aside="), named_backup(data, text, "apart=")};
}

void forget_aside(const fs::path& data) {
    std::error_code ec;
    if (!fs::exists(unread_file(data), ec)) return;
    std::string ignored;
    (void)write_unread(data, {{}, unread(data).apart}, ignored);
}

void forget_apart(const fs::path& data) {
    std::error_code ec;
    if (!fs::exists(unread_file(data), ec)) return;
    std::string ignored;
    (void)write_unread(data, {unread(data).aside, {}}, ignored);
}

fs::path committed_folder(const fs::path& data) {
    const Unread now = unread(data);
    return now.apart.empty() ? save_folder(data) : now.apart;
}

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
            // (The only whole save is kept as a backup: the game began anew without it.)
            if (!(folders.old_wanted() ? detail::set_aside(data, folders.old, error) : remove_folder(folders.old, error)) ||
                !move_folder(folders.committed, folders.old, error)) return false;
            if (stop && !stop(Step::old_aside)) return false;
        }
        if (!move_folder(folders.next, folders.committed, error)) return false;
        if (stop && !stop(Step::new_in_place)) return false;
    } else if (folders.action() == RecoveryPreview::Action::restore_old) {
        // Only the save before (a swap that lost save.new some other way): it's the committed one.
        if (!move_folder(folders.old, folders.committed, error)) return false;
    }
    else if (!put_in_place(data, stop)) return true;
    if (folders.old_wanted()) return true;  // (at_startup puts it in place, and keeps the damaged one as a backup)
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

// Each file of `from` in `to`, one that can't be read with zeros in its place.
static bool copy_what_can_be_read(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    fs::create_directories(to, ec);
    std::array<char, 65536> buffer;
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        const fs::path target = to / it->path().lexically_relative(from);
        const auto type = it->symlink_status(fec).type();
        if (type == fs::file_type::directory) {
            fs::create_directories(target, fec);
        } else if (type == fs::file_type::regular && !detail::copy_file(it->path(), target, buffer, false, error)) {
            const auto size = it->file_size(fec);
            FILE* const f = fec ? nullptr : qilin::rt::open_file(target, "wb");
            if (!f) return false;
            std::fclose(f);
            fs::resize_file(target, size, fec);
        }
        if (fec) {
            error = "can't make " + utf8(target) + ": " + fec.message();
            return false;
        }
    }
    if (ec) error = "can't copy " + utf8(from) + ": " + ec.message();
    else error.clear();
    return !ec;
}

static fs::path due_file(const fs::path& data) { return data / "save.due"; }

void mark_due(const fs::path& data, bool unread) {
    (void)qilin::rt::write_file_atomically(due_file(data), unread ? "unread\n" : "due\n");
}

void forget_due(const fs::path& data) {
    std::error_code ec;
    fs::remove(due_file(data), ec);
}

bool keep_due(const fs::path& data, std::string& error, const StopAt& stop) {
    error.clear();
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(due_file(data), ec))) return true;
    if (!recover(data, error)) return false;
    const fs::path work = working_folder(data);
    bool there = false;
    if (!directory_state(work, there, error)) return false;
    if (!there || (damaged_save(work) && whole_save(committed_folder(data)))) {
        forget_due(data);
        return true;
    }
    bool unread_there = false;
    if (FILE* const f = qilin::rt::open_held_file(due_file(data), "rb")) {
        unread_there = std::fgetc(f) == 'u';
        std::fclose(f);
    }
    for (fs::recursive_directory_iterator it(work, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec))
            if (FILE* const f = qilin::rt::open_held_file(it->path(), "r+b")) {
                (void)qilin::rt::sync_file(f);
                std::fclose(f);
            }
    if (unread_there || !unread(data).apart.empty()) {
        if (!publish_beside_unread(data, work, error, stop, true)) return false;
    } else {
        if (!move_folder(work, new_folder(data), error) || (stop && !stop(Step::complete))) return false;
        std::string late;  // (complete: the next recover finishes what this one can't)
        if (!recover(data, late, stop) && late.empty()) return false;
    }
    forget_due(data);
    std::fprintf(stderr, "save: the one that couldn't be written before is kept now\n");
    return true;
}

bool open_working(const fs::path& data, std::string& error, bool anew) {
    if (!keep_due(data, error)) return false;
    if (!recover(data, error) || !recover_working(data, error)) return false;
    const fs::path committed = committed_folder(data), work = working_folder(data);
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
    if (!(anew ? copy_what_can_be_read(committed, tmp, error) : copy_tree(committed, tmp, false, error, {}) == Copied::ok) ||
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

static bool commit_now(const fs::path& data, std::string& error, const StopAt& stop, bool unread_there) {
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
    if (damaged_save(tmp) && whole_save(committed_folder(data))) {
        std::string ignored;
        remove_folder(tmp, ignored);
        error = "what the game wrote is not a whole save: the one there stays";
        return false;
    }
    if (unread_there || !unread(data).apart.empty()) return publish_beside_unread(data, tmp, error, stop);
    return detail::publish_prepared(data, tmp, error, stop);
}

bool commit(const fs::path& data, std::string& error, const StopAt& stop, bool unread) {
    error.clear();
    const bool kept = commit_now(data, error, stop, unread);
    if (!kept && !error.empty()) tell_not_saved(data);  // (without a reason `stop` ended it)
    return kept;
}

bool commit_again(const fs::path& data, std::string& error, bool unread) {
    error.clear();
    return commit_now(data, error, {}, unread);
}

}  // namespace nx::save
