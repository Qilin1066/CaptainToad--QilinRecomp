# Add-on content and saves

What the 1.3.0 game (AArch64 `main`) asks of nn::aoc, nn::fs's add-on content and its save data, read from its
code, and how the runtime answers. Tests: `runtime/save/tests/aoc_test.cpp`, `runtime/save/tests/save_test.cpp`.

## The two packs

| Title id | Index | Name | Version | RomFS |
|---|---|---|---|---|
| `01009BF0072D5001` | 1 | Special Episode: Shifty Shrine | 65536 (1.1) | 174 files, 254 MB: `ObjectData/` (153 `.szs`), `StageData/` (21 stages) |
| `01009BF0072D5002` | 2 | Special Episode | 0 | one file, `data.szs`, 1 byte |

The add-on content base id is the application id + 0x1000 = `01009BF0072D5000`; a pack's index is its title id
minus that. The second pack holds no data: owning it is what counts on the console, and this game never mounts it.

## What the game calls

The game imports `nn::aoc::CountAddOnContent()`, `nn::aoc::ListAddOnContent(int*, int, int)`,
`nn::fs::QueryMountAddOnContentCacheSize(unsigned long*, int)`, `nn::fs::MountAddOnContent(const char*, int, void*,
unsigned long)` and `nn::fs::Unmount`. It does not import `PrepareAddOnContent`, `GetAddOnContentBaseId` or the
listing with an application id: indexes are fixed in its code.

`Application::init`, once, after `al::SystemKit::createFileLoader`:

1. `al::FileLoader::listupAocCountent()`: `n = CountAddOnContent()`; if `n >= 1`, an array of `n` ints and
   `ListAddOnContent(array, 0, n)`, whose result is the count it keeps.
2. `al::FileLoader::mountAOCFileDevice(1)`: only if index 1 is in that list.
   `QueryMountAddOnContentCacheSize(&size, 1)`, `new[size]`, the mount name formatted `"aoc_v%d"` with the index
   (`aoc_v1`), `MountAddOnContent("aoc_v1", 1, cache, size)`; on success a `sead::NinAocFileDevice` named `aoc` on
   that mount becomes the loader's add-on content device.
3. `al::isExistArchive("ObjectData/RisingDangerStep")` (through the loader, which asks the add-on content device
   first, then the RomFS): there, the loader's content version is 1 (`GameDataFile::isValidAOCVer`). That archive is
   only in the 1.1 pack.

From then on every archive the game loads (`al::FileLoader::isExistArchive`, `loadArchive`) is looked up on
`aoc_v1:/` first and on the RomFS after, so the pack's stages and objects sit over the base game's.
`GameDataFile::isOpenSeasonSp2` and `isAlreadyShowWelcomeMessage` ask whether the device is mounted (the Shifty
Shrine episode, its welcome message). `nn::err::ShowUnacceptableAddOnContentVersionError` and
`nn::ec::ShowShopAddOnContentList` are the console's dialogs (logged, and said in a banner).

## How the runtime answers (runtime/src/hle_fs.cpp, hle_system.cpp)

- `layout.txt`'s `aoc.<title id> = <folder>` lines (the player kit writes them for each pack it extracts) fill
  `process().aoc`.
- `CountAddOnContent` and `ListAddOnContent` give the indexes of packs whose configured folders exist (title id minus
  `01009BF0072D5000`, from 1 to 0xFFF; other ids are ignored), in ascending order whatever the order in layout.txt,
  from the offset asked, at most the count asked.
- `QueryMountAddOnContentCacheSize` gives 0x1000; `MountAddOnContent(name, index)` mounts the pack's folder read
  only under the game's name, or answers "target not found" for an index not present; a name already mounted is
  refused, and `Unmount` takes it away. Paths can't leave the pack's folder.

All of it is as the game needs: index 1 is the Shifty Shrine pack, mounted as `aoc_v1`, and its RisingDangerStep
archive is where the game looks. With only the second pack, it is listed and index 1 isn't mounted, as on the
console. No change to the runtime was needed.

Checked: `toad_aoc_test` calls the host functions as the game does on made-up layouts (both packs given in reverse
order, list offsets and limits, the mount and its files, read-only, nothing outside the pack, mounting twice, an
index not present, unmount and mount again, only the second pack, none, other games' ids).
`toad_aoc_test --real <folder>` does the same on extracted packs (`<folder>/<title id>/`); on the real packs it
finds both, lists 1 and 2, mounts `aoc_v1` and finds `ObjectData/RisingDangerStep.szs` there.

Extracting the packs: the player kit does it from the player's NSPs, or
`python tools/switch/nsp.py --keys prod.keys --title-keys title.keys romfs <pack>.nsp <game>/aoc/<title id>`.

## Saves

`al::SaveDataSequenceInitDir` (on its own thread) takes the user (`nn::account::TryOpenPreselectedUser`, else the
first of `ListAllUsers`), then `nn::fs::EnsureSaveData(uid)` and `nn::fs::MountSaveData("save", uid)`. The game's
`SaveDataAccessSequence` reads and writes one file, `save:/GameData.bin`, through a buffer of 0x8000 bytes
(`al::requestInitSaveDir("GameData.bin", 0x8000, 2)`, `requestReadSaveData`, `requestWriteSaveData`), and commits
(`nn::fs::CommitSaveData("save")`) after writing. Its header: the CRC-32 (sead::HashCRC32, the usual one) of the
bytes from 4 to `size`, the save's version, then `size`; a read checks that `size` is at least 4, no more than was
read, the version, and the CRC when `size` is all that was read.

The runtime keeps the save data in `<data folder>/save` (so the file is `<data folder>/save/GameData.bin`), the data
folder being `qilin/captaintoad` in the user's application data, or `TOAD_SAVE_DIR`.

The save is committed as on the console (`runtime/save/include/nx/save/commit.hpp`, test `toad_commit_test`). The
game's "save" mount is a working copy, `<data folder>/save.work`, made fresh from the committed save at each
`MountSaveData` and removed at the last `Unmount`, so writes that were never committed are gone at the next mount or
start. `CommitSaveData` copies the working copy to `save.tmp`, flushes each file and folder to the disk, renames it
`save.new` (the commit point), then moves `save` to `save.old`, `save.new` to `save` and removes `save.old`. At the
next start or mount, a `save.tmp` left by a crash is dropped (the save before stays) and a `save.new` is swapped in
(the save after), so a crash leaves one save or the other, whole.

## Save import (runtime/save, `toad_save`)

At the first start, before the game runs, the program looks for this game's save in the Switch emulators' folders
and offers to bring it in (`nx::save::at_startup`). Searched, on Windows (`%APPDATA%`), macOS (`~/Library/Application
Support`) and Linux (`$XDG_DATA_HOME` for the yuzu family, `$XDG_CONFIG_HOME` for Ryujinx, and the flatpaks):

- Citron, Eden, Yuzu, Suyu, Sudachi, Torzu: `<emulator>/nand/user/save/0000000000000000/<user id>/01009BF0072D4000/`,
  and the NAND folder the emulator's `qt-config.ini` names (`nand_directory=`) if it was moved.
- Ryujinx, Ryubing: `<emulator>/bis/user/save/<save id>/0/` (or `/1`, the working copy), the save id looked up in the
  emulator's save index `bis/system/save/8000000000000000/0/imkvdb.arc` (account saves of program
  01009BF0072D4000). Without a readable index, saves with a valid `GameData.bin` are listed as not confirmed (other
  games on this engine use the same file name); those are not offered at the first start, only in the menu.

Saves are listed with confirmed ones first, valid ones first, then the most recently written. The first start offers
valid, confirmed saves (a message box, or `TOAD_IMPORT_SAVE=1|<n>`; `TOAD_IMPORT_SAVE=0`
skips the search); `<data folder>/save-import.txt` records the answer. A start that couldn't ask (no message box
shown, a headless run without `TOAD_IMPORT_SAVE`) records nothing, so the next start asks. It never asks when a save is
already there.

An import backs up the existing save to `<data folder>/save-backup-<date>-<time>` before publishing the incoming copy.
If the final swap is interrupted, the next launch finishes it. The emulator's save is only read.

If the save is there but can't be read, the game begins anew. Its first save puts the old one aside, whole, as
`<data folder>/save-backup-<date>-<time>`, and takes its place. If the old one can't be renamed either, the new save
stays beside it in `save-backup-<date>-<time>--new` and is loaded from there, also at the next start, until the old one can
be moved. The game shows the folder's name both when it happens and at the next start.

Open **Settings → Console → Import save** to browse emulator saves and local backups. Select **Import on next start** to
queue a save, or **Cancel queued import** to clear it. The current game keeps using its existing save until it
closes. The next start backs it up and applies the queued save.

Use `captaintoad --check-save <file or folder> --json` to inspect a save before importing it.
Invalid saves report a reason such as `short_header`, `truncated`, or `checksum_mismatch`.
The report includes the stored size when it can be observed and the declared version and size when the header is readable.
Use `--profile-status <folder> --json` to see the save recovery action and staging state without applying recovery.
Use `--save-queue-status --data-dir <folder> --details --json` to inspect the queued, previous, and incoming copies.
The report identifies which copy will be applied and any invalid or obstructed staging paths.
