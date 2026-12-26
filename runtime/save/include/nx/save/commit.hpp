// Save data the way the console keeps it: the game writes a working copy, and nn::fs::CommitSaveData makes that
// copy the save in one step. A crash before the commit leaves the save as it was; a crash during it leaves either
// the save before or the save after, never a mix. A working copy that was never committed is gone at the next mount.
//
// In the data folder (import.hpp's save_folder):
//   save/       the committed save, what the next start reads
//   save.work/  the working copy: the folder the game's "save:" mount points at while it runs
//   save.tmp/   the next committed save while it's copied out and flushed to disk (a crash here: dropped)
//   save.new/   the same, complete (renamed from save.tmp): from here the commit finishes even after a crash
//   save.old/   the committed save it replaces, until save.new has taken its name
//   save.due    there while save.work holds a save the game committed that couldn't be kept (a full disk)
//   save-unread.txt  a save that couldn't be read, and where it was put (Unread, below)
//
// Runtime code: no std::format.
#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace nx::save {

std::filesystem::path working_folder(const std::filesystem::path& data);

struct RecoveryPreview {
    enum class Action { none, promote_next, restore_old, blocked };
    Action action = Action::none;
    std::filesystem::path source;
    bool temporary_copy = false;
    bool previous_copy = false;
    std::string error;
};

// Reports the source recovery would use and which extra copies are present without changing any paths.
RecoveryPreview preview_recovery(const std::filesystem::path& data);

// The points a commit passes, in order (each file copied, then the rest), for the tests' crashes.
enum class Step { copied_file, copied, complete, old_aside, new_in_place };
// Called at each step; false stops there as if the program had died (tests). Empty: never stops.
using StopAt = std::function<bool(Step)>;

// Finishes a commit cut short after save.new was complete, or drops one cut short before; nothing to do on a
// clean folder. Run before anything reads the committed save. False (and `error`) if the folders can't be put
// right; the committed save, if any, is still in save/ or save.new/.
bool recover(const std::filesystem::path& data, std::string& error, const StopAt& stop = {});

// A save that was there and couldn't be read, while the game went on from nothing and saved. The old one is put aside
// whole, as a backup (<data>/save-backup-<time>), and the new one takes its place. Where the old one can't even be
// renamed, the new one stays beside it in a folder of its own (save-backup-<time>--new, a backup too): that is the save
// from then on, for each mount and each start, and recover puts it in its place as soon as the old one can be moved.
struct Unread {
    std::filesystem::path aside;  // the last one put aside, until forget_aside
    std::filesystem::path apart;  // the committed save's folder while save/ can't be moved
};
Unread unread(const std::filesystem::path& data);
// The player knows where the old save is.
void forget_aside(const std::filesystem::path& data);
// The new save isn't wanted any more (another is brought in): it stays among the backups.
void forget_apart(const std::filesystem::path& data);
// The committed save's folder: save/, or `apart`.
std::filesystem::path committed_folder(const std::filesystem::path& data);

// recover, then a fresh working copy of the committed save (an empty one if there's none), dropping whatever
// working copy was there: what nn::fs::MountSaveData sees. `anew`: the game has gone on without the save, which can't be
// read: a file that can't be copied is there with zeros for it, to be written.
bool open_working(const std::filesystem::path& data, std::string& error, bool anew = false);

// The working copy becomes the committed save: copied to save.tmp and flushed, renamed save.new, then swapped in.
// False (and `error`) if it didn't get as far as save.new: the committed save is the one before. True once save.new
// is complete, with `error` set if the swap itself failed (the next recover finishes it). False with no error when
// `stop` stopped it. `unread`: the committed save couldn't be read: it is kept (Unread, above).
bool commit(const std::filesystem::path& data, std::string& error, const StopAt& stop = {}, bool unread = false);
// One that failed, tried again: without telling the player once more.
bool commit_again(const std::filesystem::path& data, std::string& error, bool unread = false);

// A commit failed though the working copy is whole: noted, for this run's end or the next start to keep that copy itself.
// `unread`: as commit's.
void mark_due(const std::filesystem::path& data, bool unread = false);
// Before the working copy is changed again, and once the save is kept.
void forget_due(const std::filesystem::path& data);
// The working copy so noted becomes the save by renaming alone, which needs no room on the disk. Only when the game
// doesn't use it any more: at the program's end or its start. False (and `error`): it is still there, and still noted.
bool keep_due(const std::filesystem::path& data, std::string& error, const StopAt& stop = {});

// What the player should be told of their save, for the program to show (the log has the details): the last thing that
// happened since it was asked. From any thread.
enum class Trouble : int {
    none,
    not_saved,  // the game's save couldn't be kept
    disk_full,  // the same, for want of room
    restored,   // the save was damaged and a backup took its place at the start
    not_restored,  // the save is damaged and the backup, or the save before, couldn't be put in its place
    not_imported,  // the queued import couldn't be put in place
};
void tell(Trouble trouble);
// The game's save couldn't be kept: tell()s whether there is no room on the disk of the data folder, or something else.
void tell_not_saved(const std::filesystem::path& data);
Trouble take_trouble();

}  // namespace nx::save
