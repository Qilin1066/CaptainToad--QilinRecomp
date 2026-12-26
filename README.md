# Captain Toad: Treasure Tracker — QilinRecomp

A native PC port of *Captain Toad: Treasure Tracker* for Nintendo Switch, by static recompilation: the game's AArch64 code is lifted to C++ ahead of time and built for the host, the Switch's operating system services are provided by the runtime, and its NVN graphics run on Vulkan 1.3. It is one of the Qilin family of recomps and shares their front end: the window, Vulkan presentation, controllers, sound output, data folders, the player kit and the release tooling.

**Status: in development.** The first course plays through to course clear from the title screen, on Windows, and every course loads and plays when it is started directly; what is still missing or wrong is being worked on. The Android app is experimental. See [`docs/switch-analysis.md`](docs/switch-analysis.md) for what the game is made of and [`CHANGELOG.md`](CHANGELOG.md) for what each version adds.

From source, playing takes five steps, each once: [build](#building), [extract your game files](#game-files), [lift and build the game](#the-game-program), [make the shader pack](#shader-pack), [play](#playing). The player downloads (`tools/player-kit`) do the same behind one window; their `README.txt` says how.

What the launcher's and the game's messages mean, and what helps: [troubleshooting](docs/troubleshooting.md).

## Your game files

**Supported release:** Captain Toad: Treasure Tracker for Nintendo Switch, title ID `01009BF0072D4000`, with its **1.3.0 update** (`01009BF0072D4800`, v196608), whose 64-bit program the port is built from; the update's RomFS is a patch over the game's, so both are needed. The *Special Episode* add-on content is optional.

**What to choose:** the folder holding your game files as NSP files, the game as a cartridge image (XCI) if you have it so (the game, its 1.3.0 update, any add-on content; one file may hold several of them) with your own console's `prod.keys` (and `title.keys` for eShop copies) in it or in a `keys` folder inside it; or a folder you extracted the game into (`exefs/` and `romfs/`). A dump that your tool cut into pieces (`Game.xci` as a folder of `00`, `01` ..., or `Game.xc0`, `Game.xc1` ...) is read as it is. Choose the folder, not a single file; compressed files (NSZ, XCZ) aren't read. Nothing is uploaded, and nothing written holds your keys.

For an extracted collection, you can select a parent folder with one complete 1.3.0 build immediately inside it, such as `extracted/v196608/`. Keep that build's `exefs/` and updated `romfs/` together. The launcher reads extracted add-ons in `aoc/` from either the build folder or the selected collection folder. If both contain the same add-on, the build folder takes precedence. You can also select the build's `exefs/` folder directly when `romfs/` sits beside it.

**Make one from your own console:** dump the game and its 1.3.0 update as NSP files, with your console's keys, as [Game files](#game-files) says.

**Check your files:** the NSPs' own records of the game's title ID and the update's title ID and version (v196608), with their content keys; for an extracted folder, the ExeFS `main`'s build ID `8f75c9b8b7ff69d96d6fbd6533a5930120985b2d`, its `sdk` and the `romfs` folder. `qilin identify <folder> --json` checks them (the launcher runs it when you choose the folder) and prints `This is Captain Toad: Treasure Tracker with its 1.3.0 update: the right files.` (for an extracted folder, `This is Captain Toad: Treasure Tracker 1.3.0, extracted: the right files.`). Another title is named with its title ID and version ("This folder's files aren't Captain Toad: Treasure Tracker (they are title … version …)").

## Building

| Compiler | Minimum |
|---|---|
| GCC | 14 |
| Clang | 19 |
| Xcode (AppleClang) | 16 |
| MSVC | Visual Studio 2022 17.10 (the front end and its tests only) |

CMake fetches SDL3, the Vulkan headers, volk and Dear ImGui at pinned versions. The runtime core and what the lifted code calls (`runtime/include/nx/cpu.h`) use GNU extensions: they need GCC or Clang. MSVC's own compiler builds the rest, but not the game.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

That builds the front end, the tools (`qilin`, below) and the tests, which need no game files.

On Windows, the game needs MinGW's Clang, as the downloads use: [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw) (its `bin` folder on `PATH`), with Ninja:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
```

The icon and file details (`.rc`) need a resource compiler: LLVM-MinGW has one (if CMake doesn't find it, add `-DCMAKE_RC_COMPILER=llvm-windres`). With a compiler that has none (Zig's, for example), add `-DQILIN_WINDOWS_RESOURCES=OFF`: the programs are then built without their icon.

## Game files

Nothing from the game is in this repository, and nothing built from it may be shared. You need:

- your own dump of the game, version **1.3.0**: the game and its 1.3.0 update (v196608), as NSP files. The game's own code is the 32-bit build; the update's is the 64-bit one this port is built from, and its RomFS is a patch over the game's, so both are needed;
- optionally the *Special Episode* add-on content;
- the keys of **your own** console (`prod.keys`, and `title.keys` for eShop titles). They are read where you keep them; nothing copies them, and nothing written contains them.

Put the NSP (or XCI) files in one folder and extract them into a game folder **outside the repository** (the shader step refuses one inside it). About 2 GB, under a minute:

```sh
build/qilin extract "<folder with your NSP files>" --out <game folder> --keys <your prod.keys, or its folder>
```

It checks the files first and says what is wrong: the update missing, the game missing, another version, keys that don't fit. Without `--keys` it looks for `prod.keys` in the NSP folder, its `keys` subfolder, `~/.switch` and the Switch emulators' keys folders. It writes the ExeFS (`exefs/`), the RomFS with the update applied (`romfs/`), the add-on content (`aoc/<title ID>/`) and `layout.txt`, which names them for the game. Run again, it does nothing unless the NSP files changed.

Or with Python alone (3.12 with `pycryptodome`), before building:

```sh
python tools/switch/nsp.py --keys <your prod.keys> --title-keys <your title.keys> exefs "<1.3.0 update>.nsp" <game folder>/exefs
python tools/switch/nsp.py --keys <your prod.keys> --title-keys <your title.keys> romfs "<1.3.0 update>.nsp" <game folder>/romfs --base "<game>.nsp"
```

then write `<game folder>/layout.txt` yourself:

```
exefs = exefs
romfs = romfs
```

(Add-on content: `nsp.py ... romfs "<add-on>.nsp" <game folder>/aoc/<title ID>` and a line `aoc.<title ID> = aoc/<title ID>` for each.) `--title-keys` can be left out when the NSP holds its ticket.

## The game program

Lifting the game's code to C++ needs Python 3.12 with `capstone` and `lz4`. It writes its files on up to 8 processes (`--jobs N` or `QILIN_LIFT_JOBS`; fewer when memory is short, about 270 MB each, and 700 MB for the one that leads them). On one process it takes about four minutes for both modules. With `--stamp <file>`, a second lift with the same lifter and module does nothing. The generated C++ (about 310 MB) is the game's code in another form, so it too stays outside the repository:

```sh
python -m recomp <game folder>/exefs/main <generated>/main --name main --base 0x4000000000 \
    --dispatched runtime/game/data/v130_dispatched.txt
python -m recomp <game folder>/exefs/sdk  <generated>/sdk  --name sdk  --base 0x4010000000
```

`--reach short --with <the other module>` on both leaves out the functions that nothing seems to reach, about a third of the code. If the game calls one all the same, it stops and names it (`docs/runtime-interfaces.md`).

Then configure the build with it and build the program `captaintoad` (half an hour or more: the lifted code is large):

```sh
cmake -S . -B build -DTOAD_GENERATED=<generated>
cmake --build build --parallel --target captaintoad
```

## Shader pack

The game's shaders are translated to SPIR-V ahead of time, into `shaders.pack` in the game folder, beside `exefs` (it is your game's data too). Without it the game runs but draws nothing, and says so when it starts.
To keep the pack elsewhere, add `shaders = path/to/shaders.pack` to `layout.txt`. Relative paths start at the game folder.

```sh
python tools/gpu/build_shader_cache.py --romfs <game folder>/romfs --exefs <game folder>/exefs \
    --work <game folder>/shader-work --out <game folder>/shaders.pack --threads 4 --clean \
    --translator <shader_xlate>
```

About a minute and a half with 4 threads (`--threads`: up to half your processors; each takes a few hundred MB). Run again, it does nothing unless the game files or the translator changed.

The translator is a program of its own, built on .NET, but running it needs no .NET:

- `--translator`: a published `shader_xlate` (`shader_xlate.exe` on Windows). A player download holds one for its platform in `kit/bin`; or publish one with `python tools/gpu/publish_translator.py --out <folder> --rid win-x64` (or `linux-x64`, `linux-arm64`, `osx-arm64`, `osx-x64`) on any machine with the .NET 10 SDK.
- Without `--translator`, with the .NET 10 SDK installed, the script downloads the translator's source at a pinned, checked commit and builds it in the work folder.

## Playing

```sh
build/captaintoad --game <game folder>
```

`--game` is the folder with `layout.txt`. Run `captaintoad --check-layout <folder>` to check the layout and report whether the shader pack is present. Add `--check-modules` to verify the ExeFS module headers and segment ranges, `--check-add-ons` to check listed add-on folders, or `--require-shaders` to require a readable, nonempty shader pack index. Run `captaintoad --version` to print the build. F1 or Esc (a controller's Back + Start) opens settings and pauses gameplay. F11 or Alt+Enter switches full screen, F3 shows the frame times, and F9 or F12 saves a PNG of the current game image in the data folder's `screenshots/` directory. The first start builds the graphics pipelines recorded runs have met, and keeps them for the next; **Console → Prepare every effect at the start** adds the others.
Use `--check-shader-pack <file> --records --json` to inspect shader records, stage counts, and malformed record offsets without initializing Vulkan.
When building a pack, use `build_shader_cache.py --plan --json` with the usual paths to check its cache status without
downloading tools or writing files. Use `--force` to retranslate a current pack while reusing its extracted jobs.

Add `--json` to `--check-layout` for a machine-readable report with resolved paths, shader pack details, and per-module
and per-add-on results. An individual result has a null validity field when its optional check was skipped.
Add `--inventory` for file counts and sizes under ExeFS, RomFS, and listed add-ons. The scan counts redirected
entries without following them. Repeat `--require-resource <relative RomFS path>` to verify specific files.

On the menu's **Controls** page, choose **Add** on a Switch button's row and press a key, a controller button, the mouse's middle or side buttons, or turn its wheel to bind it (`mouse:Middle`, `Back`, `Forward`, `WheelUp`, `WheelDown` in the file; the left button is the touch screen and the right one the motion sensor). Esc cancels. Click a binding to remove it. Use **Reset** on a row to restore one control's defaults, or **Defaults** to restore all controls. **Stick dead zone** adjusts how much movement near the centre is ignored. **Circular stick response** applies the same threshold in every direction. These settings are saved in `captaintoad.ini`.
Filter the binding table by control, key, or controller input, or choose **Unbound controls only**.
Use `--list-controls` to inspect default bindings from a terminal. Pass `--settings <file or profile>`
for custom bindings, `--unbound` to find unused controls, or `--require <control>` to check a required binding.
Use `--search <words>` for names and labels, `--kind key|pad` for one input type, or `--input <binding>` to find which controls use a key or button.
Use `--shared` to list inputs assigned to several controls and `--reject-shared` to make a shared assignment fail the check.
Use `--export-bindings <source> <new-file>` to copy only the button and key mappings. Launch with
`--bindings <file or folder>` or set `TOAD_BINDINGS` to use another set of mappings for one run.

Under **Controls → Camera**, adjust the camera stick's sensitivity or invert either camera axis. Inversion applies to both the stick and mouse camera. You can require the middle mouse button for camera movement while using the pointer. Changes take effect while playing.

**Controller on the touch screen** draws sticks and buttons over the picture: by itself on a phone or tablet without a controller, or always. The button at the top opens the settings. Fingers beside them touch the game's own touch screen.

Under **Display → Colours**, set brightness, contrast, gamma and saturation, or choose an aid for weak red, green or blue vision. On the **Sound** page, **Sound off** silences the game and keeps the volume for later, **Mono** plays the same sound in both ears, **Balance** shifts it to one side, and **Night mode** evens out loud and quiet moments. All of them are off at first.

On the **Controls** page, **Test the controllers** shows the sticks, triggers and buttons as they are now, and the table lights up what is held. The table's last rows are the program's own: a button for the settings, one for a screenshot (the Share or Capture button at first), one that plays fast forward while it is held (**Fast forward speed**: 2, 3 or 4 times), one that hides the HUD while it is held (or, with **Press once for fast forward and the hidden HUD**, until pressed again), and the volume up, down and off. On the **Console** page, **Back up the save now** copies the save beside itself; **Import save** lists the copies.

For playing with one hand, **Left hand alone** and **Right hand alone** on the **Controls** page set every button of a controller for it: one stick walks, and turns the camera while the trigger is held. **Button that stays pressed** keeps a button pressed until it is pressed again, for running without holding it. **Pointer size** draws the pointer up to four times as large. On the **Display** page, **High contrast menu** shows the settings white on black, and **The picture shakes with blows and falls** can be switched off.

**Photo mode** on the **Display** page stops the game and gives you the camera: the sticks (or W A S D and the arrows) move and turn it, the triggers (or Page Up and Page Down) bring it nearer or further, A (or Enter) saves the picture and B (or Esc) ends it. What lies outside the game's own picture can be missing from yours.

In the settings, LB and RB (or Ctrl+Page Up and Ctrl+Page Down) turn the pages; on a touch screen, draw a page up or down with a finger. Changes are kept a moment after they are made, and what the command line holds for this run is marked beside its setting.

The settings are shown in the language chosen on the **Console** page (or the computer's): English, German, French, Spanish, Italian, Dutch, Portuguese, Russian, Japanese, Korean or Chinese. The game itself takes that language at its next start.

On the **Display** page, **Menu and overlay size** adjusts the settings text, hints, and frame-time overlay from 75% to 200%. It follows the display's text scaling and takes effect while the menu is open.
The F3 overlay also shows 95th and 99th percentile frame times, average changes between consecutive intervals,
and how often presentation exceeds the configured frame cap's time budget.

Enable **Pause when the game window loses focus** on the **Display** page to pause gameplay and sound while switching away.

In F1, tick **Original** to compare the original picture with your current display settings. Untick it to restore your settings. Display options that take effect at launch, including FSR 3, stay active during the comparison.

The Display settings offer AMD FSR 3.1.6. **Native AA** keeps the 3D render resolution and applies temporal anti-aliasing. **Quality**, **Balanced** and **Performance** render the 3D scene at progressively lower resolutions and upscale it before the game draws the HUD. FSR 3 replaces FSR 1, FXAA and SMAA while active.

**Internal resolution** is in percent of the picture on your display: 100% is the display's own. More is sharper; 50% and 75% draw the 3D scene with fewer lines too, for a slower graphics card. **Shadow resolution** doubles or quadruples the shadows; larger ones than at the start have all their memory only from the next start.

**Lower the resolution when the game is too slow** (off by default) draws the 3D scene with fewer lines, down to half, while the graphics card can't keep up with the frame cap, and in full again once it can. The HUD stays sharp. It has no effect with FSR 3.

Enable **FSR 3 frame generation** to insert one interpolated frame between game frames. Set the frame cap to half the display refresh rate, such as 30 FPS on a 60 Hz display or 60 FPS on a 120 Hz display. Restart after changing either FSR 3 setting. For a one-run override, use `TOAD_FSR3=off|native|quality|balanced|performance` and `TOAD_FSR3_FRAME_GENERATION=0|1`.

Saves, settings and the log are kept in the data folder:

| System | Data folder |
|---|---|
| Windows | `%LOCALAPPDATA%\qilin\captaintoad` |
| macOS | `~/Library/Application Support/qilin/captaintoad` |
| Linux | `$XDG_DATA_HOME/qilin/captaintoad`, else `~/.local/share/qilin/captaintoad` |

`TOAD_SAVE_DIR` (or else `QILIN_SAVE_DIR`, which the launcher sets) names another one. In it:

- `captaintoad.ini`: the settings, written with their defaults and a comment on each at the first start. The menu saves to it; any text editor works too, and deleting it brings back the defaults.
- `save/GameData.bin`: the save. At the first start, a save of this game found in a Switch emulator's folders is offered to bring in (copied; the emulator's is only read). Details: [`docs/dlc.md`](docs/dlc.md).
- To restore a backup, open **Import save** in settings and select a local backup or choose its file. The game queues the import and backs up the current save at the next launch. Use `captaintoad --check-save <file or folder>` to check a save before importing it.
- `--check-save` reports the validated save version and sizes. Use `--compare-saves <first> <second>` to compare files or folders. The command reports the first changed byte in the declared data and returns 1 when that data differs. A difference in padding alone returns 0. Both commands accept `--json`.
  Add `--details <count>` to list the first changed ranges. JSON includes counts, header differences, and padding sizes.
- Use `captaintoad --queue-save <file> --data-dir <folder>` to queue the same import from a terminal while the game is closed.
  Add `--if-empty` to preserve a queued or incomplete import. Queue, cancel, backup, and export commands accept `--json`.
- Use `--save-queue-status --data-dir <folder>` to inspect the queue and `--cancel-queued-save --data-dir <folder>` to clear it.
- Use `--backup-save --data-dir <folder>` to copy the current save while the game is closed. `--list-save-backups --data-dir <folder>` prints save file paths that can be passed to `--queue-save`.
  Use `--restore-save-backup <latest|name|label> --data-dir <folder>` to queue a local copy for the next start.
- Add `--label "Before chapter 2"` to name a manual backup for easier identification in the import menu.
- Use `--export-save <new-file> --data-dir <folder>` to copy the validated committed save to another location while the game is closed. An existing export is preserved.
- Use `--profile-status <folder> [--json]` to inspect settings, the committed save, the import queue, and backup counts without starting the game.
- Add `--json` to `--save-queue-status` for the queue state or to `--list-save-backups` for file paths, sizes, and validation results.
- `mods/` (made by you, if wanted): files in place of the game's. Each mod is a folder of its own holding `romfs/` with the files at the game's own paths, such as `mods/My colours/romfs/ObjectData/Player.szs`. A download for the console's custom firmware works as it is packed (`mods/<name>/atmosphere/contents/<id>/romfs/`); its changes to the program (`exefs`) don't. Files for the add-on content go into a folder of its title id (`mods/<name>/01009BF0072D5001/romfs/`). Unpack archives first; capitals in names don't matter. Several are laid over each other in the order of their names, or in the one you give them. The settings' **Mods** page turns each on or off, moves it up or down (the lower one counts where two have the same file) (or add `.off` to a mod's folder name); `TOAD_MODS=0` leaves all out for one run. The log's `mods:` lines say what was found. The game's own files stay as they are. Changed shaders aren't used: those come from `shaders.pack`.
- `loading-order.txt` (made by the game): the names of the files the start and each course load, in their order. The next time they are read from the disk before the game asks for them, which shortens the wait on a hard disk, a memory card or a network folder. While you play a course, the one after it in the book is read too, slowly, where at least half a gigabyte of memory stays free. Safe to delete; `TOAD_READ_AHEAD=0` leaves reading ahead out for one run.
- `players/` (once you add a player in the settings, under **Console**): the saves of the second to the eighth player, `players/2/save` and so on, and which of them plays (`chosen.txt`). The first player's save stays in `save/`. `--player <number>` (or `TOAD_PLAYER`) plays one of them for one run; the save commands take `--data-dir <data folder>/players/2`.
- `captaintoad.log`: what the last run did, after a first line naming the build (`Captain Toad: Treasure Tracker QilinRecomp <version> (Windows x86-64)`). Send it when reporting a problem.
- `pipelines/`: the graphics pipelines' cache, for this graphics card and driver, and `shaders.index`, a summary of the shader pack that spares later starts reading all of it. Safe to delete.
- `fonts/` (made by you, if wanted): the console's shared fonts, for text the computer's own fonts lack. `shared_<type>.ttf` (or `.otf`, `.ttc`, or the console's own `.bfttf` file names) for one font type, `shared.ttf` for all; `TOAD_SHARED_FONT=<file>` names one too. Without them the game's text uses the computer's fonts (Arial, Segoe UI; for Japanese, Chinese and Korean one with their characters: Yu Gothic, Microsoft YaHei, JhengHei and Malgun Gothic on Windows, Noto Sans CJK or Droid Sans Fallback on Linux and Android), and the log's `pl:` lines say which.

For one run, without changing the file, the command line can say `--fullscreen` or `--windowed`, `--docked` or `--handheld`, `--fps <30, 60, 120, 144, 240 or unlocked>`, `--interpolate` or `--no-interpolate`, `--aspect <16:9, 16:10, 21:9, 32:9 or auto>` (`auto`, or `window`: the window's own shape), `--scale <percent>`, `--volume <0 to 100>`, `--stereo`, `--surround` or `--channels <2|6>`, `--hud <edges or centre>`, `--shadows <100, 200 or 400>`, `--language <code>` (`auto` for the computer's display language, or one of `en-US`, `en-GB`, `fr`, `fr-CA`, `de`, `it`, `es`, `es-419`, `nl`, `pt`, `pt-BR`, `ru`, `ko`, `zh-Hans`, `zh-Hant`, `ja`; the region follows the language), and for every other setting `--set <name>=<value>`, by its name in the settings file and as often as you like (`--set performance_overlay=on`); and the environment `TOAD_HANDHELD` (1 or 0; on/off, true/false and yes/no too), `TOAD_FPS`, `TOAD_INTERPOLATE`, `TOAD_ASPECT`, `TOAD_SCALE`, `TOAD_VOLUME`, `TOAD_CHANNELS`, `TOAD_HUD`, `TOAD_SHADOWS` and `TOAD_LANGUAGE`, the same values (`TOAD_SET` takes several of the others, with `;` between them). The command line's win. Testing without a player: [`docs/testing.md`](docs/testing.md).

Use `--window-size 1280x720` to set the window or headless capture size for one run. It takes precedence over `TOAD_WINDOW`.
Use `--screenshot-dir <folder>` to save F9 screenshots in a different folder.
On desktop and hostless builds, launch with `--data-dir <folder>` to keep saves, settings and logs in a separate folder.
The argument takes precedence over `TOAD_SAVE_DIR` and `QILIN_SAVE_DIR`.
Run `--print-data-folder --json` to see the selected folder, its source, and the expected locations for settings,
save data, logs, screenshots, and pipeline caches without creating the folder.
Use `--monitor "Display name"`, `--gpu "Graphics device name"`, or `--sound-device "Playback device name"` to select a
device for one run. Enter the name shown in settings, or use `auto` for the default selection.
Run `captaintoad --list-devices monitor`, `--list-devices gpu`, or `--list-devices sound` to list names without opening a game.
Use `--list-devices controller --json` to see mapped and unmapped controllers, vendor and product IDs, and
available motion, touchpad, and rumble capabilities.
Monitor JSON identifies the active video driver and primary display. It lists display bounds,
usable bounds, content scale, and the current and desktop display modes.
Add `--require <name>` to check a specific device. Monitor and sound inventories also accept
`--require-driver <name>`. Sound checks can require a sample rate and channel count, and controller checks
can require mapped input, rumble, motion sensors, or a touchpad.
Use `--check-settings <file or profile>` to find settings errors without opening the game.
`--normalize-settings <source> <new-file>` migrates a copy to the current format. Add `--recover`
to keep valid settings and use defaults for invalid ones. `--compare-settings <left> <right>`
shows differences in loaded values and accepts repeatable `--section` filters. All three accept `--json`.
Use `--show-settings --settings <file or profile> --json -- <runtime options>` to preview effective values
and see which environment variable or command-line argument supplied each override. Use `--changed` to
display only differences from the profile, `--no-env` to ignore environment overrides, or `--ini` to emit all
effective settings as an INI file on standard output.
Use `--merge-settings <base> <new-file> --patch <file>` to apply only the settings present in a patch.
Repeat `--patch` to apply files in order. Add `--dry-run --json` to list the fields that would change.
Sound-device JSON lists the SDL audio driver, the system's current default, and the reported sample rate,
channel count, and period size for each output. Outputs with identical names receive numbered choices
in the listing and settings menu. Their numbering follows the current enumeration order.
Use the numbered name when the GPU inventory lists multiple adapters with the same driver name. Add `--json` for machine-readable results.
Use `--vsync` or `--no-vsync`, `--pause-unfocused` or `--no-pause-unfocused`, and `--sound-latency <10-200>` for one launch.
Their environment equivalents are `TOAD_VSYNC`, `TOAD_PAUSE_UNFOCUSED`, and `TOAD_SOUND_LATENCY`. Sound latency is in milliseconds.

## Android

Each release has an Android APK, `CaptainToad--QilinRecomp-<version>-android.apk`, that lifts and builds the game on the phone itself from your own game files. A computer is needed only to extract them. It needs Android 13 or newer, an ARM64 phone with a Vulkan 1.3 driver, and about 8 GB free for the build (once built, the game takes about 3 GB). Play with a controller, or with the sticks and buttons drawn on the screen while you play by touch (`touch_controls`, `touch_size` and `touch_opacity`; the button at the top, or Back, opens the settings).

1. Extract your game with its 1.3.0 update into a folder (`qilin extract`, [above](#game-files)): the folder holding `exefs/main`, `exefs/sdk` and `romfs`. If you have built the game on a computer, its download has done that already: the folder is `game` in the launcher's `work` folder. Copy it to the phone.
2. Download the APK from the release and open it to install it (allow your browser or file manager to install apps when Android asks). If you installed an earlier preview APK, uninstall it first: the release APKs are signed with the project's own key, which the previews weren't, and Android won't install one over the other. Later releases install over this one and keep your copied game, saves and settings; the game is then built once more.
3. Open the app, **Choose game folder** (the folder from step 1), then **Build game**. The build takes a long time on a phone; keep it plugged in. It goes on while you use another app or the screen is off, and one that was stopped goes on where it was; so does the copy of your game folder, when you choose the same folder again. Then **Play**.

**Save troubleshooting log** saves the build's log, the game's and that of the game before it in one file to send when reporting a problem. **Free up space** removes the game's copy and build, or only what the next app update would build quicker with; your saves and settings stay. **Mods** adds a mod from its folder (the one holding `romfs`) or removes one, and **Screenshots to the gallery** puts those taken in the game in `Pictures/Captain Toad`.

## Layout

| Folder | What |
|---|---|
| `recomp/` | The AArch64 lifter: NSO loading, function discovery, jump tables, C++ emission |
| `runtime/` | What lifted code runs on: the guest CPU state and its helpers (`include/nx`), and the family's shared runtime pieces (`include/qilin`, `src`); [docs/runtime-interfaces.md](docs/runtime-interfaces.md) |
| `host/` | The family's host layer: window, Vulkan, controllers, audio, data folders, picture post-processing |
| `tools/switch/` | Reading your NSP dumps (PFS0, NCA, BKTR updates, RomFS) and inspecting NSO modules |
| `tools/tests/` | Checks that need no game files |
| `docs/` | Analysis and design notes |

Before changing anything, read [docs/shared-lessons.md](docs/shared-lessons.md): how faults are found, how improvements are judged, and what each fault taught, for all 18 sister ports.

## Versions and changes

Releases are tagged `vX.Y.Z`; every release is recorded in [`CHANGELOG.md`](CHANGELOG.md). The version lives in `project(... VERSION ...)` in `CMakeLists.txt`.

## Licence

All rights reserved. No licence is granted for this project's own code or documentation: nobody may use, copy, change or distribute it without the owner's explicit written permission ([LICENSE](LICENSE)). Previously released versions remain subject to the licenses under which they were distributed. Third-party code copied or adapted into this repository keeps its own licence and copyright header; [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md) lists each piece with its source, licence and files. The dependencies CMake fetches keep theirs: SDL3 (zlib), the Vulkan headers (Apache-2.0 or MIT), volk (MIT), Dear ImGui (MIT), SMAA (MIT) and AMD FidelityFX FSR 1 (MIT).

Captain Toad: Treasure Tracker, its code and data, belong to Nintendo and are not covered by anything here: you need your own copy.

This is an unofficial fan project, not affiliated with or endorsed by Nintendo. Nintendo, Nintendo Switch and Captain Toad are trademarks of Nintendo; they are used here only to name the game this project works with. The repository carries no Nintendo artwork, logos, code, data or keys.
