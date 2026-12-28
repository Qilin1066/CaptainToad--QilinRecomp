// The save data's commit (commit.hpp) on made-up saves: the working copy and what a mount sees, a commit, a crash
// between writing and committing, and a crash at every step of a commit (the commit stopped there, then the next
// start's recovery): the save is always the one before or the one after, whole.
#include <chrono>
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
#include <aclapi.h>
#else
#include <unistd.h>
#endif

#include "../src/save_tree.hpp"
#include "nx/save/commit.hpp"
#include "nx/save/import.hpp"
#include "nx/save/players.hpp"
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
        const std::u8string name = it->path().lexically_relative(root).generic_u8string();
        t[std::string(name.begin(), name.end())] =
            std::string(std::istreambuf_iterator<char>(f), {});
    }
    return t;
}

void write_tree(const fs::path& root, const Tree& t) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    for (const auto& [name, text] : t) {
        const fs::path p = root / fs::path(name).make_preferred();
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
// The same for a save that couldn't be read: the new save is loaded or the old one is still in its place, and the old one
// is whole somewhere at every step, under a name of its own.
void crash_beside_unread(const fs::path& root) {
    for (int at = 0;; at++) {
        const fs::path data = root / ("unread-" + std::to_string(at));
        std::string error;
        play(data, kBefore);
        check(commit(data, error), "unread: the first save: " + error);
        play(data, kAfter);
        int steps = 0;
        std::optional<Step> died;
        (void)commit(data, error, [&](Step s) {
            if (died || steps++ != at) return !died;
            died = s;
            return false;
        }, true);
        const std::string where = "unread, crash at step " + std::to_string(at);
        const Tree found = restart(data);
        const bool kept = !died || *died >= Step::complete;
        check(found == (kept ? kAfter : kBefore), where + ": the save is " + describe(found));
        std::error_code ec;
        const auto backups = list_save_backups(data, ec);
        check(kept ? backups.size() == 1 && read_tree(backups[0]) == kBefore : backups.empty(), where + ": the old one is kept, once");
        check(unread(data).apart.empty() && (!kept || unread(data).aside == backups[0]), where + ": and its name");
        check(open_working(data, error) && read_tree(working_folder(data)) == found, where + ": and mounts");
        if (kept) {  // (nothing of it is left to happen: a commit like any other, and an import)
            write_tree(working_folder(data), kBefore);
            check(commit(data, error) && read_tree(save_folder(data)) == kBefore && list_save_backups(data, ec).size() == 1, where + ": later commits");
            forget_aside(data);
            check(!fs::exists(data / "save-unread.txt"), where + ": forgotten once told");
        }
        if (!died) break;
        check(at < 20, "unread: the commit comes to its end");
    }
    // A note changed by hand names no folder outside the data folder.
    const fs::path data = root / "unread-named";
    write_tree(data / "save", kBefore);
    write_tree(root / "outside", kAfter);
    for (const char* name : {"../outside", "save-backup-/../../outside", "outside", "save-backup-none"}) {
        std::ofstream(data / "save-unread.txt", std::ios::binary) << "apart=" << name << "\n";
        check(committed_folder(data) == save_folder(data) && restart(data) == kBefore, std::string("unread: a note naming ") + name);
    }
}

// The last save of a run, for which there was no room: kept at the end by renaming, cut off at any step, beside a save that
// can't be read or not.
void crash_in_keep_due(const fs::path& root, bool beside) {
    for (int at = 0;; at++) {
        const fs::path data = root / ((beside ? "due-beside-" : "due-") + std::to_string(at));
        std::string error;
        play(data, kBefore);
        check(commit(data, error), "due: the first save: " + error);
        play(data, kAfter);
        detail::room_for_test = 10;
        check(!commit(data, error, {}, beside) && !error.empty(), "due: no room");
        mark_due(data, beside);
        int steps = 0;
        std::optional<Step> died;
        (void)keep_due(data, error, [&](Step s) {
            if (died || steps++ != at) return !died;
            died = s;
            return false;
        });
        const std::string where = std::string(beside ? "due beside" : "due") + ", crash at step " + std::to_string(at);
        std::error_code ec;
        (void)at_startup(data, Environment{}, {});
        detail::room_for_test = -1;
        check(read_tree(save_folder(data)) == kAfter && !leftovers(data) && !fs::exists(data / "save.due"), where + ": the last save is there");
        const auto backups = list_save_backups(data, ec);
        check(beside ? backups.size() == 1 && read_tree(backups[0]) == kBefore : backups.empty(), where + ": the one before");
        check(open_working(data, error) && read_tree(working_folder(data)) == kAfter && commit(data, error), where + ": and the game goes on: " + error);
        if (!died) break;
        check(at < 10, "due: comes to its end");
    }
}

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

// Several players, the first one's save where it always was.
void test_players(const fs::path& root) {
    const fs::path data = root / "players-data";
    std::error_code ec;
    fs::remove_all(data, ec);
    const Tree first{{"GameData.bin", "the first player's"}, {"sub/more.bin", "x"}};
    write_tree(data / "save", first);
    std::string error;
    auto list = players(data);
    check(list.size() == 1 && list[0].number == 1 && list[0].name.empty() && !list[0].saved.empty(), "players: one at first");
    check(chosen_player(data) == 1 && player_folder(data, 1) == data && !fs::exists(data / "players"),
          "players: the first is the data folder itself, and looking makes nothing");
    check(!choose_player(data, 2, error) && !error.empty(), "players: one there isn't can't be chosen");

    const auto fresh = add_player(data, error);
    check(fresh == 2 && !has_save(player_folder(data, 2)), "players: a new one starts empty");
    const auto copy = add_player(data, error, 1);
    check(copy == 3 && read_tree(save_folder(player_folder(data, 3))) == first, "players: or with a copy");
    {
        const fs::path apart = root / "players-with-save-kept-beside";
        const fs::path source = apart / "save-backup-20261201-120000";
        write_tree(source, first);
        std::ofstream(apart / "save-unread.txt") << "apart=" << source.filename().string() << '\n';
        check(committed_folder(apart) == source && !fs::exists(save_folder(apart)), "players: fallback-save fixture");
        const auto copied = add_player(apart, error, 1);
        check(copied == 2 && read_tree(save_folder(player_folder(apart, 2))) == first && read_tree(source) == first,
              "players: copy the active committed save kept beside the usual folder");
    }
    check(!add_player(data, error, 7) && !error.empty(), "players: nobody's save can't be copied");
    check(choose_player(data, 2, error) && chosen_player(data) == 2, "players: chosen");
    // Their folder is a data folder: the game's mount and commit, a backup, and no offer of an emulator's save.
    const fs::path second = player_folder(data, 2);
    check(open_working(second, error), "players: the second's save mounts");
    write_tree(working_folder(second), {{"GameData.bin", "the second player's"}});
    check(commit(second, error) && read_tree(save_folder(second)) == Tree{{"GameData.bin", "the second player's"}},
          "players: the second's commit is the second's save");
    check(read_tree(data / "save") == first, "players: and the first's is as it was");
    bool asked = false;
    fs::remove_all(save_folder(second), ec);
    (void)at_startup(second, Environment{}, [&](const std::vector<Found>&) { asked = true; return std::optional<size_t>{}; });
    check(!asked, "players: nobody is asked for an emulator's save");

    check(name_player(data, 1, "  Toadette\n", error) && name_player(data, 3, std::string(47, 'a') + "\xc3\xa9", error), "players: named");
    list = players(data);
    check(list.size() == 3 && list[0].name == "Toadette" && list[2].name == std::string(47, 'a'),
          "players: a name is one line of whole characters");
    check(name_player(data, 1, "", error) && players(data)[0].name.empty(), "players: a name taken away");

    check(!remove_player(data, 1, error), "players: the first stays");
    check(remove_player(data, 2, error) && chosen_player(data) == 1 && players(data).size() == 2,
          "players: one removed; the first plays again");
    size_t kept = 0;
    for (const auto& entry : fs::directory_iterator(data / "players"))
        kept += entry.path().filename().string().starts_with("removed-2-");
    check(kept == 1, "players: what was removed is kept");
    for (int n : {2, 4, 5, 6, 7, 8}) check(add_player(data, error) == n, "players: the free numbers in order");
    check(!add_player(data, error) && !error.empty() && !fs::exists(data / "players" / "new.tmp"), "players: eight at most");
    std::ofstream(data / "players" / "chosen.txt") << "99\n";
    check(chosen_player(data) == 1, "players: a choice that makes no sense is the first's");
    // Both files as other editors write them: UTF-8 with its mark, UTF-16, an old one-byte encoding, and half a letter.
    const auto written = [&](const char* file, std::string_view bytes) {
        std::ofstream(data / "players" / fs::path(file).make_preferred(), std::ios::binary | std::ios::trunc).write(bytes.data(), std::streamsize(bytes.size()));
    };
    written("chosen.txt", "\xEF\xBB\xBF" "2");
    check(chosen_player(data) == 2, "players: the choice in UTF-8 with a mark");
    written("chosen.txt", {"\xFF\xFE" "2\0\r\0\n\0", 8});
    check(chosen_player(data) == 2, "players: the choice in UTF-16");
    const std::pair<std::string_view, const char*> names[] = {{{"\xFF\xFE" "Z\0o\0\xEB\0", 8}, "Zo\xC3\xAB"}, {{"\xFE\xFF\0Z\0o\0\xEB", 8}, "Zo\xC3\xAB"},
        {"\xEF\xBB\xBF" "Zo\xC3\xAB", "Zo\xC3\xAB"}, {"Zo\xEB", "Zo\xC3\xAB"}, {{"\xFF\xFE\x3D\xD8\0\xDE\0\xD8", 8}, "\xF0\x9F\x98\x80\xEF\xBF\xBD"}};
    for (const auto& [bytes, name] : names) {
        written("2/name.txt", bytes);
        check(players(data)[1].name == name, "players: a name in another encoding");
    }
    fs::remove_all(data, ec);
}

// Many starts of one data folder, as a player's: files written, changed, moved and deleted, commits, and the program
// gone at any moment, also while the next start puts a commit right. What a start sees is always a whole save, and the
// one the moment calls for: the new one from the step on at which it was complete.
void random_sessions(const fs::path& root) {
    std::mt19937 rng(18);
    const auto below = [&](unsigned n) { return unsigned(rng() % n); };
    const fs::path data = root / "random-sessions";
    const std::string names[] = {"GameData.bin", "Other.bin", "Sub/Inner.bin", "Sub/Deep/x.bin", "Sub2/y.bin", "\xE3\x82\xBB.bin"};
    Tree saved;     // the committed save
    bool ended = true;  // the last session's program is gone (or there was none)
    Tree working;
    int commits = 0, crashes = 0;
    const auto path = [&](const std::string& name) {
        return working_folder(data) / fs::path(std::u8string(name.begin(), name.end()));
    };
    for (int step = 0; step < 400 && !failures; step++) {
        std::string error;
        if (ended) {
            if (!below(3)) {  // the program dies during the repair, once or twice
                for (unsigned again = 1 + below(2); again; again--) {
                    int left = int(below(3));
                    (void)recover(data, error, [&](Step) { return left-- > 0; });
                }
            }
            error.clear();
            check(open_working(data, error), "random: the start opens the save: " + error);
            working = read_tree(working_folder(data));
            check(working == saved, "random step " + std::to_string(step) + ": the start sees " + describe(working) + ", want " + describe(saved));
            check(!leftovers(data), "random: nothing is left of a commit cut short");
            ended = false;
            continue;
        }
        const std::string& name = names[below(6)];
        switch (below(6)) {
        case 0:
        case 1: {
            std::string bytes(below(3) ? below(5000) : 0, char('a' + below(26)));
            if (!bytes.empty()) bytes[bytes.size() / 2] = '\0';
            fs::create_directories(path(name).parent_path());
            std::ofstream(path(name), std::ios::binary) << bytes;
            working[name] = bytes;
            break;
        }
        case 2:
            fs::remove(path(name));
            working.erase(name);
            break;
        case 3: {
            const std::string& to = names[below(6)];
            if (!working.contains(name) || to == name) break;
            fs::create_directories(path(to).parent_path());
            fs::remove(path(to));
            fs::rename(path(name), path(to));
            working[to] = working[name];
            working.erase(name);
            break;
        }
        case 4:  // gone without a commit: the changes with it
            ended = true;
            break;
        default: {
            const bool dies = below(2);
            int left = int(below(unsigned(working.size()) + 5));
            bool complete = false;
            const bool ok = commit(data, error, [&](Step at) {
                complete |= at == Step::complete;
                return !dies || left-- > 0;
            });
            check(error.empty(), "random: a commit's error: " + error);
            commits++;
            if (complete) saved = working;
            if (ok) check(complete, "random: a commit that says so is complete");
            if (dies && !ok) ended = true, crashes++;
            else check(read_tree(save_folder(data)) == saved && !leftovers(data), "random: a commit's save is in place at once");
            break;
        }
        }
    }
    check(failures || (commits > 25 && crashes > 8), "random: only " + std::to_string(commits) + " commits, " + std::to_string(crashes) + " cut short");
    std::error_code ec;
    fs::remove_all(data, ec);
}

}  // namespace

namespace {

// A disk that is full after any number of bytes: the mount and the commit fail, say so, and leave the save as it was, with
// nothing of their own left lying there; with room again both work.
void full_disk(const fs::path& root) {
    const fs::path data = root / "full";
    size_t all = 0;
    for (const auto& [name, text] : kAfter) all += text.size();
    for (size_t room = 0; room < all; room += room < 8 || room + 8 > all ? 1 : 4099) {
        write_tree(save_folder(data), kBefore);
        write_tree(working_folder(data), kAfter);
        std::string error;
        take_trouble();
        detail::room_for_test = int64_t(room);
        const bool kept = commit(data, error);
        const std::string after = " with room for " + std::to_string(room) + " bytes";
        check(!kept && !error.empty() && take_trouble() != Trouble::none, "a commit fails and is told of" + after);
        check(read_tree(save_folder(data)) == kBefore && read_tree(working_folder(data)) == kAfter && !leftovers(data),
              "the save, the working copy and nothing else" + after);
        detail::room_for_test = int64_t(room / 2);
        check(!open_working(data, error) && read_tree(save_folder(data)) == kBefore && !leftovers(data), "a mount fails too" + after);
        detail::room_for_test = -1;
        check(commit(data, error) && read_tree(save_folder(data)) == kAfter, "with room again it is kept");
    }
    detail::room_for_test = -1;
}

// Nobody may make a file or folder in `folder` (or may again).
bool keep_from_writing(const fs::path& folder, bool keep) {
#if defined(_WIN32)
    static PACL before = nullptr;
    static PSECURITY_DESCRIPTOR owner = nullptr;
    std::wstring name = folder.wstring();
    if (!keep) {
        const DWORD back = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, before, nullptr);
        LocalFree(owner), owner = nullptr, before = nullptr;
        return back == ERROR_SUCCESS;
    }
    if (GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &before, nullptr, &owner) != ERROR_SUCCESS)
        return false;
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof sid;
    if (!CreateWellKnownSid(WinWorldSid, nullptr, sid, &size)) return false;
    EXPLICIT_ACCESSW deny{};
    deny.grfAccessPermissions = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
    deny.grfAccessMode = DENY_ACCESS;
    deny.grfInheritance = NO_INHERITANCE;
    BuildTrusteeWithSidW(&deny.Trustee, sid);
    PACL now = nullptr;
    if (SetEntriesInAclW(1, &deny, before, &now) != ERROR_SUCCESS) return false;
    const DWORD set = SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, now, nullptr);
    LocalFree(now);
    return set == ERROR_SUCCESS;
#else
    std::error_code ec;
    fs::permissions(folder, fs::perms::owner_write, keep ? fs::perm_options::remove : fs::perm_options::add, ec);
    return !ec && (!keep || geteuid() != 0);  // (root writes anywhere)
#endif
}

void folder_kept_from_writing(const fs::path& root) {
    const fs::path data = root / "read-only";
    write_tree(save_folder(data), kBefore);
    bool kept = keep_from_writing(data, true);
    // (An administrator's program whose right to restore files is switched on makes folders wherever it wants.)
    std::error_code ec;
    if (kept && fs::create_directory(data / "probe", ec)) {
        fs::remove(data / "probe", ec);
        kept = false;
        std::puts("commit_test: nothing keeps this account from writing: a folder that can't be written isn't tried");
    }
    if (kept) {
        std::string error;
        take_trouble();
        check(!open_working(data, error) && !error.empty(), "a folder that can't be written: no working copy, and why");
        check(!commit(data, error) && !error.empty() && take_trouble() == Trouble::not_saved, "nor a commit, and it is told of");
        check(preview_recovery(data).action == RecoveryPreview::Action::none && read_tree(save_folder(data)) == kBefore,
              "the save can still be read there");
    }
    keep_from_writing(data, false);
    std::string error;
    check(open_working(data, error) && read_tree(working_folder(data)) == kBefore, "writable again: mounted");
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
    test_players(root);
    random_sessions(root);
#if defined(_WIN32)
    // In folders past the 260 characters that Windows opens otherwise, named in the form without that limit.
    const fs::path deep = fs::path(L"\\\\?\\" + fs::absolute(root).make_preferred().native()) / std::string(120, 'a') / std::string(120, 'b');
    basics(deep);
    crash_before_commit(deep);
    crash_in_commit(deep, false);
    crash_in_commit(deep, true);
    leftover_states(deep);
    test_players(deep);
    fs::remove_all(deep.parent_path());
#endif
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
    {
        // Write-protected files in the save's folder (copied from a CD, unpacked so): each commit still goes through.
        const fs::path data = root / "write-protected";
        write_tree(save_folder(data), kBefore);
        for (const char* name : {"GameData.bin", "Sub/Inner.bin"})
            fs::permissions(save_folder(data) / name, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                            fs::perm_options::remove);
        fs::permissions(save_folder(data) / "Sub", fs::perms::owner_write, fs::perm_options::remove);
        std::string error;
        const auto start = std::chrono::steady_clock::now();
        check(open_working(data, error), "open a write-protected save: " + error);
        write_tree(working_folder(data), kAfter);
        check(commit(data, error) && error.empty() && read_tree(save_folder(data)) == kAfter && !leftovers(data),
              "commit over a write-protected save: " + error);
        check(commit(data, error) && error.empty() && !leftovers(data), "and again: " + error);
        check(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500), "without waiting for the files");
        const auto written = fs::file_time_type::clock::now() - std::chrono::hours(5);
        fs::last_write_time(working_folder(data) / "GameData.bin", written);
        check(commit(data, error), "commit an older file");
        const auto off = fs::last_write_time(save_folder(data) / "GameData.bin") - written;
        check(off < std::chrono::seconds(3) && off > -std::chrono::seconds(3), "a committed file keeps its time");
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
        // And the file that says who plays: held, the first player's save was played instead.
        std::string who;
        check(add_player(data, who) == 2 && choose_player(data, 2, who), "a second player: " + who);
        const HANDLE list = CreateFileW((data / "players" / "chosen.txt").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        check(list != INVALID_HANDLE_VALUE, "hold the players' choice");
        std::thread letting_it_go([list] { Sleep(150), CloseHandle(list); });
        check(chosen_player(data) == 2, "the chosen player plays, though the file was held for a moment");
        letting_it_go.join();
    }
    {
        const fs::path data = root / "failed-player-removal";
        const fs::path profile = player_folder(data, 2);
        std::string error;
        check(add_player(data, error) == 2 && choose_player(data, 2, error), "choose the player to remove");
        write_tree(save_folder(profile), kBefore);
        const HANDLE held = CreateFileW((save_folder(profile) / "GameData.bin").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "hold the selected profile's save against renaming");
        if (held != INVALID_HANDLE_VALUE) {
            check(!remove_player(data, 2, error) && !error.empty() && chosen_player(data) == 2 &&
                      read_tree(save_folder(profile)) == kBefore,
                  "a failed profile rename preserves its selection and save");
            CloseHandle(held);
        }
        check(choose_player(data, 2, error), "select the second player before trying a held selection file");
        const HANDLE choice = CreateFileW((data / "players" / "chosen.txt").c_str(), GENERIC_READ, FILE_SHARE_READ,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(choice != INVALID_HANDLE_VALUE, "hold the selection against replacement");
        if (choice != INVALID_HANDLE_VALUE) {
            check(!remove_player(data, 2, error) && !error.empty() && chosen_player(data) == 2 &&
                      read_tree(save_folder(profile)) == kBefore,
                  "failure to update the selection leaves the profile in its slot");
            CloseHandle(choice);
        }
        check(remove_player(data, 2, error) && chosen_player(data) == 1 && !fs::exists(profile),
              "removal can be retried and clears the selection once successful");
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
    crash_beside_unread(root);
    crash_in_keep_due(root, false);
    crash_in_keep_due(root, true);
    full_disk(root);
    folder_kept_from_writing(root);
    fs::remove_all(root, ec);
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_commit_test: ok\n");
    return 0;
}
