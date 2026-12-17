// Save data committed in one step (commit.hpp): copy, flush to disk, rename, swap.
#include "nx/save/commit.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <set>
#include <system_error>
#include <vector>

#include "nx/save/import.hpp"
#include "save_tree.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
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

FILE* open_file(const fs::path& p, bool write) {
#ifdef _WIN32
    return _wfopen(p.c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(p.c_str(), write ? "wb" : "rb");
#endif
}

// An open file's data, to the disk itself.
bool sync_file(FILE* f) {
#ifdef _WIN32
    return _commit(_fileno(f)) == 0;
#elif defined(__APPLE__)
    return fcntl(fileno(f), F_FULLFSYNC) == 0 || fsync(fileno(f)) == 0;  // fsync alone stops at the drive's cache
#else
    return fsync(fileno(f)) == 0;
#endif
}

// A folder's entries (files made in it, names changed), to the disk. On Windows the moves are written through
// instead (move()), and NTFS journals the rest.
void sync_folder(const fs::path& p) {
#ifdef _WIN32
    (void)p;
#else
    const int fd = ::open(p.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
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
#ifdef _WIN32
    // A folder is refused for a moment (ACCESS_DENIED, SHARING_VIOLATION) while another program holds a file in it:
    // a virus scanner or the search indexer reading the save just written, a sync client. Tried again for up to
    // two seconds, as qilin::rt::rename_file does for a file, before the save is given up.
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) break;
        const DWORD code = GetLastError();
        if (tries == 200 || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION)) {
            error = "can't rename " + utf8(from) + " to " + utf8(to) + ": " + std::system_category().message(int(code));
            return false;
        }
        Sleep(10);
    }
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    if (ec) {
        error = "can't rename " + utf8(from) + " to " + utf8(to) + ": " + ec.message();
        return false;
    }
#endif
    sync_folder(to.parent_path());
    return true;
}

bool copy_file(const fs::path& from, const fs::path& to, bool durable, std::string& error) {
    FILE* in = open_file(from, false);
    if (!in) {
        error = "can't read " + utf8(from);
        return false;
    }
    FILE* out = open_file(to, true);
    if (!out) {
        std::fclose(in);
        error = "can't write " + utf8(to);
        return false;
    }
    std::vector<char> buffer(1 << 16);
    bool ok = true;
    for (size_t n; ok && (n = std::fread(buffer.data(), 1, buffer.size(), in)) > 0;)
        ok = std::fwrite(buffer.data(), 1, n, out) == n;
    ok = ok && !std::ferror(in) && std::fflush(out) == 0 && (!durable || sync_file(out));
    std::fclose(in);
    ok = std::fclose(out) == 0 && ok;
    if (!ok) error = "can't copy " + utf8(from) + " to " + utf8(to);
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
            folders.push_back(target);
        } else if (fs::is_regular_file(status)) {
            if (!copy_file(it->path(), target, durable, error)) return Copied::failed;
            if (durable && stop && !stop(Step::copied_file)) return Copied::stopped;
        }
    }
    if (ec) {
        error = "can't read " + utf8(from) + ": " + ec.message();
        return Copied::failed;
    }
    if (durable)
        for (const fs::path& f : folders) sync_folder(f);
    return Copied::ok;
}

bool equal_trees(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(b, ec))) return false;
    std::set<fs::path> entries;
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

bool recover(const fs::path& data, std::string& error, const StopAt& stop) {
    error.clear();
    const fs::path committed = save_folder(data), next = new_folder(data), old = old_folder(data);
    bool has_committed = false, has_next = false, has_old = false;
    if (!directory_state(committed, has_committed, error) || !directory_state(next, has_next, error) ||
        !directory_state(old, has_old, error)) return false;
    // A copy that never became save.new: the commit it belonged to didn't happen.
    bool has_tmp = false;
    if (!directory_state(tmp_folder(data), has_tmp, error) ||
        (has_tmp && !remove_folder(tmp_folder(data), error))) return false;
    if (has_next) {
        // Complete: finish the swap.
        if (has_committed) {
            if (!remove_folder(old, error) || !move_folder(committed, old, error)) return false;
            if (stop && !stop(Step::old_aside)) return false;
        }
        if (!move_folder(next, committed, error)) return false;
        if (stop && !stop(Step::new_in_place)) return false;
    } else if (!has_committed && has_old) {
        // Only the save before (a swap that lost save.new some other way): it's the committed one.
        if (!move_folder(old, committed, error)) return false;
    }
    std::string ignored;  // save.old left behind is harmless: the next recover removes it
    remove_folder(old, ignored);
    return true;
}

bool open_working(const fs::path& data, std::string& error) {
    if (!recover(data, error)) return false;
    const fs::path committed = save_folder(data), work = working_folder(data);
    std::error_code ec;
    fs::create_directories(committed, ec);
    if (ec) {
        error = "can't make " + utf8(committed) + ": " + ec.message();
        return false;
    }
    // Finish the fresh copy before discarding any working files. A failed
    // copy must never become the next commit's source.
    const fs::path tmp = tmp_folder(data);
    if (copy_tree(committed, tmp, false, error, {}) == Copied::ok &&
        remove_folder(work, error) && move_folder(tmp, work, error)) return true;
    std::string ignored;
    remove_folder(tmp, ignored);
    return false;
}

bool commit(const fs::path& data, std::string& error, const StopAt& stop) {
    // A commit before this one cut short: finished (or dropped) first, so save.new is free.
    if (!recover(data, error)) return false;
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
    return detail::publish_prepared(data, tmp, error, stop);
}

}  // namespace nx::save
