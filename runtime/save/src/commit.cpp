// Save data committed in one step (commit.hpp): copy, flush to disk, rename, swap.
#include "nx/save/commit.hpp"

#include <cstdio>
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

// Renames a folder (the target must not exist) and makes the change last.
}  // namespace

namespace detail {

bool remove_folder(const fs::path& p, std::string& error) {
    std::error_code ec;
    fs::remove_all(p, ec);
    if (!ec) return true;
    error = "can't remove " + utf8(p) + ": " + ec.message();
    return false;
}

bool move_folder(const fs::path& from, const fs::path& to, std::string& error) {
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH)) {
        error = "can't rename " + utf8(from) + " to " + utf8(to) + ": " +
                std::system_category().message(int(GetLastError()));
        return false;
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
    if (!remove_folder(tmp_folder(data), error)) return false;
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
    if (!remove_folder(work, error)) return false;
    return copy_tree(committed, work, false, error, {}) == Copied::ok;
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
