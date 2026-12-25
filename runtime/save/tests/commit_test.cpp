// The save data's commit (commit.hpp) on made-up saves: the working copy and what a mount sees, a commit, a crash
// between writing and committing, and a crash at every step of a commit (the commit stopped there, then the next
// start's recovery): the save is always the one before or the one after, whole.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "../src/save_tree.hpp"
#include "nx/save/commit.hpp"
#include "nx/save/import.hpp"
#include "qilin/rt/file.hpp"

namespace fs = std::filesystem;
using namespace nx::save;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        failures++;
    }
}

// A save: each file's path (from the save's root, '/'-separated) and contents.
using Tree = std::map<std::string, std::string>;

Tree read_tree(const fs::path& root) {
    Tree t;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        std::ifstream f(it->path(), std::ios::binary);
        t[it->path().lexically_relative(root).generic_string()] =
            std::string(std::istreambuf_iterator<char>(f), {});
    }
    return t;
}

void write_tree(const fs::path& root, const Tree& t) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    for (const auto& [name, text] : t) {
        const fs::path p = root / fs::path(name);
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
}

bool leftovers(const fs::path& data) {
    return fs::exists(data / "save.tmp") || fs::exists(data / "save.new") || fs::exists(data / "save.old");
}

std::string describe(const Tree& t) {
    std::string s = "{";
    for (const auto& [name, text] : t) s += " " + name + "=" + text.substr(0, 12);
    return s + " }";
}

// The save before and after: a file changed, one dropped, one added, one in a folder.
const Tree kBefore = {{"GameData.bin", std::string(0x8000, 'a')}, {"Old.bin", "old"}, {"Sub/Inner.bin", "inner 1"}};
const Tree kAfter = {{"GameData.bin", std::string(0x8000, 'b')}, {"New.bin", "new"}, {"Sub/Inner.bin", "inner 2"}};

// The game running on `data`: a mount (open_working), then its writes.
void play(const fs::path& data, const Tree& writes) {
    std::string error;
    check(open_working(data, error), "mount: " + error);
    write_tree(working_folder(data), writes);
}

// A start of the program after a crash, then the save it finds.
Tree restart(const fs::path& data) {
    std::string error;
    check(recover(data, error), "recover: " + error);
    check(!leftovers(data), "recover: nothing left but the save");
    return read_tree(save_folder(data));
}

void recovery_preview(const fs::path& root) {
    using Action = RecoveryPreview::Action;
    const auto data = root / "preview";
    check(preview_recovery(data).action == Action::none && !fs::exists(data),
          "preview does not create an empty profile");
    write_tree(data / "save.old", kBefore);
    write_tree(data / "save.tmp", kAfter);
    const auto restore = preview_recovery(data);
    check(restore.action == Action::restore_old && restore.source == data / "save.old" &&
              restore.temporary_copy && restore.previous_copy && !fs::exists(save_folder(data)),
          "preview identifies a recoverable previous save without restoring it");
    write_tree(data / "save.new", kAfter);
    const auto promote = preview_recovery(data);
    check(promote.action == Action::promote_next && promote.source == data / "save.new" &&
              read_tree(data / "save.new") == kAfter && read_tree(data / "save.old") == kBefore,
          "a complete pending save takes precedence over the previous copy");
    std::ofstream(save_folder(data)) << "preserve this";
    const auto blocked = preview_recovery(data);
    check(blocked.action == Action::blocked && !blocked.error.empty() && fs::is_regular_file(save_folder(data)),
          "preview diagnoses an obstruction with no filesystem changes");
}

void basics(const fs::path& root) {
    const fs::path data = root / "basics";
    std::string error;

    // The first mount: an empty save and an empty working copy.
    check(open_working(data, error), "first mount: " + error);
    check(fs::is_directory(save_folder(data)) && read_tree(save_folder(data)).empty(), "first mount: an empty save");
    check(fs::is_directory(working_folder(data)) && read_tree(working_folder(data)).empty(), "first mount: an empty copy");

    // Written, not committed: the save is untouched, and the next mount doesn't see it.
    write_tree(working_folder(data), kBefore);
    check(read_tree(save_folder(data)).empty(), "written: the save untouched until the commit");
    check(open_working(data, error) && read_tree(working_folder(data)).empty(), "remount: the uncommitted writes are gone");

    // Committed: the save is the working copy; the working copy stays as it was.
    write_tree(working_folder(data), kBefore);
    check(commit(data, error) && error.empty(), "commit: " + error);
    check(read_tree(save_folder(data)) == kBefore, "commit: the save is what was written");
    check(read_tree(working_folder(data)) == kBefore, "commit: the working copy as it was");
    check(!leftovers(data), "commit: nothing left but the save and the copy");

    // A second commit over the first (files changed, dropped and added).
    write_tree(working_folder(data), kAfter);
    check(commit(data, error) && error.empty(), "second commit: " + error);
    check(read_tree(save_folder(data)) == kAfter, "second commit: the save is the second one, nothing of the first");
    check(!leftovers(data), "second commit: nothing left");

    // The next mount: the committed save.
    check(open_working(data, error) && read_tree(working_folder(data)) == kAfter, "mount: the committed save");

    // No working copy: no commit, the save untouched.
    fs::remove_all(working_folder(data));
    check(!commit(data, error) && !error.empty(), "commit without a working copy: refused, with a reason");
    check(read_tree(save_folder(data)) == kAfter, "commit without a working copy: the save untouched");
}

// The program dies after the game wrote its save and before it committed: the next start has the save before.
void crash_before_commit(const fs::path& root) {
    const fs::path data = root / "before-commit";
    std::string error;
    play(data, kBefore);
    check(commit(data, error), "crash before commit: the first save: " + error);
    play(data, kAfter);  // and the program dies here
    check(restart(data) == kBefore, "crash before commit: the save before");
    check(open_working(data, error) && read_tree(working_folder(data)) == kBefore,
          "crash before commit: the next mount sees the save before");
}

// The program dies at the n-th step of a commit, for every n: the next start has the save before (stopped before
// save.new was complete) or the save after (from there on), whole either way. `first`: no save before it.
void crash_in_commit(const fs::path& root, bool first) {
    const Tree before = first ? Tree{} : kBefore;
    for (int at = 0;; at++) {
        const fs::path data = root / ((first ? "first-" : "in-commit-") + std::to_string(at));
        std::string error;
        if (!first) {
            play(data, kBefore);
            check(commit(data, error), "crash in commit: the first save: " + error);
        }
        play(data, kAfter);
        int steps = 0;
        std::optional<Step> died;
        const bool done = commit(data, error, [&](Step s) {
            if (steps++ != at) return true;
            died = s;  // the program dies here
            return false;
        });
        const std::string where = (first ? "first commit, crash at step " : "crash at step ") + std::to_string(at);
        if (done) {  // ran past the last step: every step has had its crash
            // 3 files copied, copied, complete, old_aside, new_in_place
            check(at == 7 && read_tree(save_folder(data)) == kAfter && !leftovers(data), where + ": commit finished");
            break;
        }
        check(error.empty(), where + ": a crash, not an error: " + error);
        const Tree found = restart(data);
        // From `complete` on (save.new is there), the commit happened.
        const bool after = died && (*died == Step::complete || *died == Step::old_aside || *died == Step::new_in_place);
        check(found == (after ? kAfter : before), where + ": the save is " + describe(found));
        check(open_working(data, error) && read_tree(working_folder(data)) == found,
              where + ": the next mount sees the same save");
        if (at > 64) {
            check(false, where + ": a commit that never ends");
            break;
        }
    }
}

// Folders a commit cut short can leave, by hand: each put right by the next start.
void leftover_states(const fs::path& root) {
    const auto setup = [&](const std::string& name, const Tree* save, const Tree* tmp, const Tree* next, const Tree* old) {
        const fs::path data = root / name;
        if (save) write_tree(save_folder(data), *save);
        if (tmp) write_tree(data / "save.tmp", *tmp);
        if (next) write_tree(data / "save.new", *next);
        if (old) write_tree(data / "save.old", *old);
        return data;
    };
    const Tree torn = {{"GameData.bin", "torn"}};
    check(restart(setup("torn-tmp", &kBefore, &torn, nullptr, nullptr)) == kBefore, "a half-copied save.tmp: dropped");
    check(restart(setup("new-ready", &kBefore, nullptr, &kAfter, nullptr)) == kAfter, "save.new complete: swapped in");
    check(restart(setup("old-aside", nullptr, nullptr, &kAfter, &kBefore)) == kAfter, "save moved aside: save.new put in");
    check(restart(setup("old-left", &kAfter, nullptr, nullptr, &kBefore)) == kAfter, "save.old left behind: removed");
    check(restart(setup("only-old", nullptr, nullptr, nullptr, &kBefore)) == kBefore, "only save.old: it's the save");
    check(restart(setup("tmp-and-new", &kBefore, &torn, &kAfter, nullptr)) == kAfter,
          "save.tmp and a complete save.new: the new one");
    check(restart(setup("nothing", nullptr, nullptr, nullptr, nullptr)).empty(), "nothing: no save");

    const fs::path obstructed = setup("obstructed", &kBefore, nullptr, nullptr, nullptr);
    std::ofstream(obstructed / "save.new") << "a file is not a complete saved tree";
    std::string error;
    check(!recover(obstructed, error) && !error.empty() && read_tree(save_folder(obstructed)) == kBefore &&
              fs::is_regular_file(obstructed / "save.new"),
          "an invalid save.new does not replace the complete save");
    fs::remove(obstructed / "save.new");
    check(recover(obstructed, error) && error.empty(), "successful recovery clears the previous error");

    const fs::path partial = setup("malformed-tmp", &kBefore, nullptr, nullptr, nullptr);
    std::ofstream(partial / "save.tmp") << "keep me";
    check(!recover(partial, error) && !error.empty() && fs::is_regular_file(partial / "save.tmp") &&
              read_tree(save_folder(partial)) == kBefore,
          "an unrelated file at the temporary path is preserved");

    const fs::path missing = root / "malformed-old";
    fs::create_directories(missing);
    std::ofstream(missing / "save.old") << "not a save tree";
    check(!recover(missing, error) && !fs::exists(save_folder(missing)) && fs::is_regular_file(missing / "save.old"),
          "an invalid old save is preserved for inspection and not mounted");
}

}  // namespace

int main() {
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / ("toad_commit_test_" + std::to_string(std::random_device{}()));
    fs::remove_all(root, ec);
    basics(root);
    recovery_preview(root);
    crash_before_commit(root);
    crash_in_commit(root, false);
    crash_in_commit(root, true);
    leftover_states(root);
    {
        const fs::path data = root / "interrupted-remount";
        write_tree(save_folder(data), kBefore);
        write_tree(data / "save.work.previous", kAfter);
        std::string error;
        check(commit(data, error) && read_tree(save_folder(data)) == kAfter &&
                  read_tree(working_folder(data)) == kAfter && !fs::exists(data / "save.work.previous"),
              "a commit recovers a working copy moved aside by an interrupted remount");
    }
    {
        const fs::path data = root / "blocked-working-copy";
        write_tree(save_folder(data), kBefore);
        std::ofstream(working_folder(data)) << "keep this file";
        std::string error;
        check(!open_working(data, error) && fs::is_regular_file(working_folder(data)) && read_tree(save_folder(data)) == kBefore,
              "remount fails without deleting a file occupying the working folder");
    }
    {
        const fs::path data = root / "leftover-working-backup";
        write_tree(save_folder(data), kBefore);
        write_tree(working_folder(data), kAfter);
        const fs::path previous = data / "save.work.previous";
        std::ofstream(previous) << "keep this obstruction";
        std::string error;
        check(commit(data, error) && read_tree(save_folder(data)) == kAfter && fs::is_regular_file(previous),
              "a current working copy can commit while a separate remount backup path is obstructed");
        check(!open_working(data, error) && read_tree(working_folder(data)) == kAfter && fs::is_regular_file(previous),
              "remount preserves the working copy when its backup path is obstructed");
    }
    {
        const fs::path data = root / "occupied-rename-target";
        const fs::path from = data / "source", target = data / "existing";
        write_tree(from, kBefore);
        fs::create_directory(target);
        std::string error;
        check(!nx::save::detail::move_folder(from, target, error) && read_tree(from) == kBefore &&
                  fs::is_empty(target) && !error.empty(),
              "a save folder move preserves an existing empty destination");
        std::error_code collision;
        qilin::rt::rename_exclusive(from, target, collision);
        check(collision && read_tree(from) == kBefore && fs::is_empty(target),
              "the exclusive rename preserves an occupied target without a caller-side precheck");
        const auto free = data / "renamed";
        qilin::rt::rename_exclusive(from, free, collision);
        check(!collision && !fs::exists(from) && read_tree(free) == kBefore, "the exclusive rename can use a free target");
    }
#if defined(_WIN32)
    {
        // The working file held alone for a moment as the game commits.
        const fs::path data = root / "held-for-a-moment";
        write_tree(save_folder(data), kBefore);
        write_tree(working_folder(data), kAfter);
        const HANDLE held = CreateFileW((working_folder(data) / "GameData.bin").c_str(), GENERIC_READ, 0, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold the working file");
        std::thread letting_go([held] { Sleep(150), CloseHandle(held); });
        std::string error;
        check(commit(data, error) && read_tree(save_folder(data)) == kAfter, "a commit waits for a held file: " + error);
        letting_go.join();
        // The committed one, as the game opens its save.
        const HANDLE kept = CreateFileW((save_folder(data) / "GameData.bin").c_str(), GENERIC_READ, 0, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(kept != INVALID_HANDLE_VALUE, "hold the committed file");
        std::thread letting_that_go([kept] { Sleep(150), CloseHandle(kept); });
        check(open_working(data, error) && read_tree(working_folder(data)) == kAfter, "a mount waits for a held file: " + error);
        letting_that_go.join();
    }
    {
        const fs::path data = root / "failed-remount";
        write_tree(save_folder(data), kBefore);
        write_tree(working_folder(data), kAfter);
        const HANDLE held = CreateFileW((save_folder(data) / "GameData.bin").c_str(), GENERIC_READ,
                                        FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold the committed file against reads");
        if (held != INVALID_HANDLE_VALUE) {
            std::string error;
            check(!open_working(data, error) && !error.empty() && read_tree(working_folder(data)) == kAfter &&
                      !leftovers(data),
                  "a failed remount preserves the entire previous working copy");
            CloseHandle(held);
            check(open_working(data, error) && read_tree(working_folder(data)) == kBefore,
                  "retrying the remount installs the whole committed save");
        }
    }
#endif
    {
        // A save that couldn't be kept is told of, once; one that was isn't.
        const fs::path data = root / "told";
        write_tree(working_folder(data), kAfter);
        std::string error;
        take_trouble();
        check(commit(data, error) && take_trouble() == Trouble::none, "a commit that went well says nothing");
        check(!commit(data, error, [](Step) { return false; }) && take_trouble() == Trouble::none, "nor a stopped one");
        fs::remove_all(working_folder(data), ec);
        const bool failed = !commit(data, error) && !error.empty();
        const Trouble told = take_trouble();
        check(failed && (told == Trouble::not_saved || told == Trouble::disk_full) && take_trouble() == Trouble::none,
              "a commit that failed is told of once");
    }
    fs::remove_all(root, ec);
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_commit_test: ok\n");
    return 0;
}
