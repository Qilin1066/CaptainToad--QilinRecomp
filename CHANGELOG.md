# Changelog

All notable changes to this project are recorded here, newest first. Past entries are never rewritten.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html):

- **0.x.y** while the recompilation is being built. A **minor** bump (0.**x**) is a milestone, for example the game starting. A **patch** bump (0.x.**y**) is a fix.
- **1.0.0** will be the first build that plays Captain Toad: Treasure Tracker end to end.

Each release is a git tag (`vX.Y.Z`) with a matching GitHub release. The version is set once, in `project(... VERSION ...)` in `CMakeLists.txt`.

## [Unreleased]

## [0.3.1] - 2026-12-18

- Tests: `qilin_padtest` runs on SDL's offscreen video driver by default, so a plain `ctest` on a desktop shows no window and takes no focus (skipped, exit 77, where Vulkan has no `VK_EXT_headless_surface`, as with most Windows drivers); a real window only with `QILIN_WINDOW_TESTS=1` or `QILIN_REQUIRE_GRAPHICS`, which CI's Test steps set.
- Scripts: the packaging scripts clear `CDPATH`, so with it set a relative `cd` no longer goes to a folder of that name elsewhere or prints the folder into a path (`$(cd ... && pwd)` held it twice); a new test, `toad_shell_syntax_test`, parses every shell script with sh and bash (bash alone for bash scripts)
- Game files: `qilin identify` and the extraction leave out an add-on content pack whose key isn't in `prod.keys`/`title.keys` (saying so) instead of failing on it, and an unreadable extra NSP in the folder (a half-downloaded copy) no longer stops the game being found. A hand-written `layout.txt` may have a UTF-8 byte order mark, Windows line ends, spaces around `=`, quoted paths and paths relative to the game folder. An extraction is redone when `romfs`, `exefs/main`, `exefs/sdk`, an add-on's folder or `layout.txt` went missing, instead of being skipped as done.
- Keys: `--keys <folder>` is the only place looked in when given (a `prod.keys` elsewhere was used quietly), `title.keys` is found in a `keys` folder beside `prod.keys`, and key files saved with a byte order mark are read.
- NSP reading (`tools/switch/nsp.py`): an XCI, NSZ, cut or damaged file is named as such in one line instead of a Python traceback; tickets with RSA-4096 or ECDSA signatures are read; personalized (console-bound) tickets are skipped as such.
- `build_shader_cache.py`: a run that stops part way (a full drive, Ctrl+C) is redone next time instead of taken as done; dotnet or git missing, a download failing and the shader pack held open by the running game are each said in one line; the player's `PYTHONPATH`/`PYTHONHOME` no longer break it.
- `stage_list.py` and `game_textures.py` work again (they called the SARC reader with the old arguments and stopped at once); a damaged archive is named and skipped.
- The settings file: a section header missing its `]` (`[sound`) no longer moves the settings under it into the wrong section; the command line takes `--fps=144` as well as `--fps 144`, and names a mistyped option (`--fulscreen`) instead of ignoring it.
- `captaintoad --help` prints the options; `--game=<folder>` works; a `TOAD_WINDOW` that isn't a size from 64x64 to 16384x16384 (`-1x-1` read as 4294967295 pixels, `10x10`) is said in the log and left out.
- Settings menu: the display and sound pages fill in their lists when opened; the window no longer leaves and re-enters full screen when another setting is applied.
- Sound: with the game set to 5.1 and a device the system opened as stereo or mono, the centre, LFE and rear channels are folded into the output instead of lost (or the output played garbled).
- Rumble: a controller the game stops using (reassigned, or rumble turned off) is stopped too, instead of rumbling until the game's next effect on it.
- Saves found in an emulator's folder: the question is asked when nothing answers it in `TOAD_IMPORT_SAVE`; a run that couldn't show the question (headless, no display) no longer records "don't import" for good.
- Saves: a save file whose last write failed (a full drive) is no longer committed over the good save.
- A crash in the game is reported (with its backtrace in `captaintoad.log`) also when the crash is a stack overflow, which used to end the game with nothing logged.
- Waits with the longest timeout (as games give "wait forever") no longer time out at once; a debug "break" the game sends only as a notification no longer stops the game.
- `--language auto` and Auto in the settings menu mean the computer's language also when `TOAD_LANGUAGE` is set.
- The shader pack is also found in the game folder when `layout.txt` names an `exefs` elsewhere (the README's place for it).
- A second copy of the game started on the same data folder (Play pressed twice) says so and stops, instead of overwriting the first's save copy and emptying its log.
- `captaintoad.log`: a log file that can't be written is said on the console.
- Graphics: shaders with clip or cull distances, dual-source blending and cube-map arrays get the device features they need (they were invalid on strict drivers); copies between integer and float textures, and of multisampled depth, are no longer sent to Vulkan as invalid blits or resolves; a sampler with mipmapping off and a minimum LOD above 0.25 is no longer invalid; with FSR 3 frame generation, resizing the window no longer leaves the present filter sampling a freed image.
- Fonts: a file in the `fonts` folder that isn't a font is named in `captaintoad.log`; on Windows, Korean text uses Malgun Gothic (it was empty boxes with Arial). The README lists the `fonts` folder.
- `TOAD_FSR3` takes any case (`Quality`) and says when its value isn't a mode, and `TOAD_FSR3_FRAME_GENERATION` other than 0 or 1 is said instead of turning frame generation off.
- Rumble: a controller no longer keeps rumbling when the game destroys or re-points the vibration target that was driving it (a scene change during an effect).
- Touch screens: a finger put down on the black bars beside the picture is no longer a touch at the picture's edge (as the mouse already did).
- `TOAD_AUDIO_CAPTURE`: when the output's format changes mid-run the capture's end is said in the log.
- The shader step no longer stops on Windows over a RomFS or archive name outside the system's code page (its job table is written as UTF-8), and a stalled download of the translator's source ends after a minute with a message.
- `qilin` (the kit's tool) on Windows reads `QILIN_PYTHON` with non-ASCII paths, and says when a step crashed (a Windows status such as a stack overflow) instead of a meaningless exit code.
- Launcher: brought up to the family's current launcher (it was the copy of two fixes ago). An update installs in a folder whose name has characters outside Windows' ANSI code page (a Cyrillic or Japanese user name); a game being replaced is put back if Windows moves it aside and then can't put the new one in place (an antivirus holding it); on Linux and macOS a download whose connection stalls ends after a minute instead of waiting for ever, and a program that can't be started leaves the last run's logs as they were; what couldn't be tidied away at the start or removed after an update is said in `tidy.log` and `update-cleanup.log`; crash reports take the newest F9 capture of the same second; a server other than GitHub turning a request away is no longer called GitHub's rate limit; the update's cleanup can no longer crash the launcher as it closes.
- The settings file: one saved as UTF-16 (Notepad's "Unicode") or with old Mac line ends (a lone CR) is read instead of every line failing and the defaults replacing it; `true`/`false` settings also take `on`/`off`, `yes`/`no` and `1`/`0` in any case; a `captaintoad.ini` that is a symbolic link is written where it points instead of being replaced by a file; the backup of a damaged file is retried while an antivirus holds it.
- On/off environment variables (`TOAD_HANDHELD`, `TOAD_INTERPOLATE`, `TOAD_AUDIO_TRACE`, `TOAD_RENDER_STATS`, `TOAD_NVN_STATS`, `TOAD_STUB_REPORT`, `TOAD_TRACE`, `TOAD_HEADLESS`, `TOAD_INPUT_LOG`, `TOAD_GPU_TIMING`, the `TOAD_PIPELINE_*` switches ...) take `1`/`on`/`true`/`yes` and `0`/`off`/`false`/`no` alike, in any case: `TOAD_AUDIO_TRACE=false` or `TOAD_INPUT_LOG=0` no longer turns the trace on, and `TOAD_HANDHELD=on` is no longer refused.
- The internal resolution is kept to frame buffers the graphics card can make (its largest image side): 400% on a phone's 2400x1080 screen asked for an image 9600 pixels wide of a card that makes 8192.
- Reading a save file at a negative offset or past its end gives the game the console's "out of range" result instead of reading nothing successfully.
- A run with no window (`TOAD_HEADLESS`, a replay's checks) no longer plays its sound on the computer's speakers (`SDL_AUDIO_DRIVER` still chooses).
- The log's settings lines no longer say `settings: settings:`; the stub report no longer lists the play-report service, parental control's initialisation or the add-on content session, which need nothing more.
- Docs: the README has `--aspect window`, `TOAD_HANDHELD`'s values; `docs/testing.md` says how on/off variables read and has `TOAD_CALL_TRACE`, `TOAD_REPLAY_THREAD_REPORT`, `TOAD_RENDER_TRACE` and `TOAD_RENDER_NO_CULL`.
- Settings menu: the Graphics device chosen is used from the next start (nothing passed it on: every start took the best-scored card); the Internal resolution list shows sizes from the window's picture (on a 1440p monitor 100% read 1920x1080); every mistake found in the settings file is shown, not only the last; binding a control while a button without a name is held takes the other button pressed.
- "Mute when in the background" also mutes a game that starts without the focus (the player clicked elsewhere during the start), instead of only after the window had gained and lost it once.
- Frame pacing follows the display's refresh when it changes (the window dragged to a monitor of another rate, full screen at another rate), not only when a setting changes.
- Controllers: one another program holds for itself is reported once, not every second; the data folder is found from `USERPROFILE` when `LOCALAPPDATA` is unset; on Linux a relative `XDG_DATA_HOME` is ignored, as the spec says, instead of putting the saves under the folder the game was started from; a `.lock` still being deleted by another program (an antivirus) counts as busy, so two copies can't run unlocked.
- Sound: the settings menu's list of devices and the sound thread reopening its output no longer race on SDL's audio start/stop count.
- Emulation: memory queries outside the address space answer as the console does (inaccessible, to the top) instead of a free region of size 0; shared memory mapped smaller than itself is refused instead of written past; an NVN memory pool initialized again without its finalize no longer leaves a freed pool in the GPU address map; fewer active window textures keep the next acquire among them.

- Build: `trim-toolchain.sh` takes the newest of several `lib/clang/<version>` folders with the Windows builtins instead of failing; CI compiles the player kit's and the benchmarks' Python scripts too.

## [0.3.0] - 2026-12-17

- Tests no longer fail only because other builds are loading the computer: toad_lifter_opt_test and toad_cpu_semantics_test keep zig's C++ library in a cache shared between runs instead of rebuilding it every run (past 300 s under load), with a 1200 s limit from measured times (up to 375 s and 231 s with every core busy); toad_audio_pump times its 20 paced frames on the test's clock and waits for the pump thread's five frames (up to 30 s) instead of a fixed 60 ms.
- **The first build is faster** (the launcher lifts and compiles the game on the player's PC):
  - The launcher now runs as many compilers as the PC has cores. Each compile asks for 600 MB (`compile_memory_mb`), not 2500. A lifted file's compiler peaks at about 150 MB, and `table.cpp`'s at 330 MB. With 2500, a 16-thread PC with 10 GB free compiled 4 files at a time.
  - The lifter writes its files on up to 8 processes (fewer when memory is short; `QILIN_LIFT_JOBS` sets the number). The output is byte for byte the same.
  - A rebuild with the same lifter and game skips the lift (`<game folder>/lift-main.stamp`, `lift-sdk.stamp`). After an update that leaves the lifter alone, every file then comes from the object cache.
  - The lifter now removes `code_NNN.cpp` files an earlier lifter wrote but this one didn't. The launcher never clears `gen/`, so they would have been compiled and linked again.
  - `nx/simd.h` includes only the SSE2/SSSE3 headers it uses, and reaches FMA through its builtin, instead of `<immintrin.h>`. Under the kit's `-march=native` that header was half a second of every lifted file's compile. The objects are the same as before.
- **The saves go where the launcher's data folder is** (`QILIN_SAVE_DIR`): with the launcher's save folder moved (its `QILIN_SAVE_DIR`), its own state and the build went there but Captain Toad still wrote its saves, settings and log to `%LOCALAPPDATA%\qilin\...`, as it read only `TOAD_SAVE_DIR`. The game now takes `TOAD_SAVE_DIR` if set, else `QILIN_SAVE_DIR` (the folder the launcher passes), else the per-user folder, as Punch-Out!!, Mario Kart: Double Dash!! and Billy Hatcher do. The pipeline cache follows it too. `qilin_paths_launcher_test` checks the folder `QILIN_SAVE_DIR` names is the one used, and that `TOAD_SAVE_DIR` wins over it.
- `qilin identify` says what was chosen when it isn't the game: one NSP file rather than its folder, an XCI cartridge image (not read: NSP files are), and another title's NSP files by title ID and version. The README's new "Your game files" section says which release works (1.3.0 with the base game), what to choose and what the check says.
- Android: after each rotation, resize or return to the app the swapchain is no longer rebuilt three more times (each with a wait for the GPU, a visible hitch): with the identity pre-transform Android calls every frame suboptimal, which is what is wanted.
- A sound device chosen in the settings and then unplugged (a USB or Bluetooth headset) no longer leaves the game silent for the rest of the session: SDL keeps such a device's stream running on a stand-in that throws the sound away, so it never looked stopped; the game now hears SDL's "device removed" and moves to the system's default (and back when it returns).
- Settings menu: changes made in it are kept when the game is left with the menu still open (the window closed, or the menu's Quit). They were saved only when the menu was closed, so that visit's changes were lost.
- Settings menu: a settings file that can't be written (a full disk, the file held by a sync client or a virus scanner) is said on screen, not only on a console the launcher doesn't show, so the player knows the changes last only until the game closes.
- Windows: the game's short sleeps (a millisecond, in the loops that wait for a load or another thread) no longer last a whole tick of Windows' timer (about 15.6 ms): they use a high-resolution timer, as the frame pacing already did. 20 sleeps of 1 ms took 300 ms before and 30 ms after.
- Textures the game clamps after one mirror (the Switch's mirror-clamp wrap modes) are drawn once, as on the console, instead of mirrored over and over, on every graphics card with Vulkan 1.2's mirror-clamp-to-edge (nearly all).
- Saves are safer: a save written to a full disk is reported to the game as a full disk (it was "locked", or not reported at all when only the final flush failed), and a save whose files can't all be written is no longer committed over the good one. On Windows, committing a save tries again for up to two seconds while a virus scanner, the search indexer or a sync client holds a file in the save folder, instead of failing the save.
- Closing the window, or Quit in the menu, while the game is committing a save lets the save finish first (it takes well under a second) instead of cutting it short and losing the newest progress.
- The "auto" language on Windows follows Windows' display language, not the regional format settings: English Windows set to Dutch or German formats no longer plays the game in Dutch or German.
- Windows: the game's timed waits end on time (the program asks for a 1 ms system timer): a 5 ms wait took 15.6 ms and a frame-long one about 22 ms, which could cost frames and stretch loads.
- Controller rumble follows the game's strength (its low and high bands on the heavy and light motors) instead of on at full strength or off: faint effects are felt and strong ones stand out.
- Settings menu: "Quit the game" asks first ("Keep playing" is focused; Esc or the controller's cancel button keeps playing), so a press meant for Close no longer loses what the game hasn't saved.
- A thread the system refuses to start now stops the game with the reason and what to do, instead of leaving a frozen window with nothing in the log.
- An error nothing caught (an exception out of the runtime) is said in `captaintoad.log` as FATAL, with what it was and the build, instead of ending the game through the C library's abort with nothing logged.
- A missing shader pack ("the game draws nothing") is said in `captaintoad.log` too, not only on the console a player launching from the launcher never sees.
- Extracting the game from NSP files: an extraction that stops part way (a full drive, an add-on pack without its data) no longer leaves up to 2 GB behind in the work folder.
- The launcher: a build that fails because the drive filled up says so, naming the drive and its free space (it said only "failed (exit code 1)", with "No space left on device" in build.log), and its text wraps only between words (a file type such as `.wbfs` was split as "(." and "wbfs").
- Windows: the data folder's `.lock` file is no longer left behind after the game closes. It is deleted when it is let go, by the game or by Windows however the game ends, as in Billy Hatcher; a player took the one left there for a sign the game hadn't closed properly.
- The launcher says how long the first build takes for this game, as the README does: half an hour or more, longer on a slower PC or one busy with other work. It said "a few minutes, up to 15 on a slower computer", as for every game, and a first build took 40 minutes on a busy PC.
- The README and the downloads' READMEs say that `QILIN_SAVE_DIR` (the launcher's) names the data folder too, after `TOAD_SAVE_DIR`.
- Android: every release now has an APK (`-android.apk`) that lifts and builds the game on the phone from your own extracted game, with no PC needed (README's Android section). It's signed with the same key every release, so updates install over it; an earlier preview APK must be uninstalled first. The Android runtime is now linked without OpenGL ES (the game draws with Vulkan): with it, the phone's build of the game couldn't link. CI builds the APK and runs its on-device toolchain (the lifter's Python, the compiler and the linker) in an Android emulator.

## [0.2.9] - 2026-12-16

- The build's version and platform are now the first line of every log and crash report, and of the message printed for a mistake on the command line.
- The settings menu now takes controller and keyboard input every time it is opened, not only the first time (Toy Commander QilinRecomp issue #11, the same menu).
- Controls page: "Defaults: face buttons by label" follows the letters printed on the pad used last. On a Switch Pro Controller or Joy-Cons it no longer swaps A with B and X with Y (it now gives the same as "by position"), and a GameCube-style pad's B and X land on the right buttons. Xbox and PlayStation pads are unchanged. The default bindings ("by position") were already right on Nintendo pads; saved bindings are kept as they are.
- Controls page: a face button is shown with the letter the connected pad prints on it (a Switch Pro Controller's A shows as "Pad A", where it used to show as "Pad B"). The settings file still names the buttons by place, as an Xbox pad does.
- Controls page: pushing the left stick while a button waits to be set no longer binds the D-pad direction (which the stick doesn't press in the game); the stick is ignored there, and the D-pad, the other buttons and the triggers bind as before.
- The game starts on more machines: where the game's memory goes is chosen at start-up to fit the machine (including Android and ARM64 Linux with a 39-bit address space), with fallbacks and a clear error saying what to do when nothing fits, instead of fixed addresses. The log says which layout was used.
- Saves are safer: a save can no longer be written outside the save folder on Windows, a file name that isn't UTF-8 no longer crashes the game, large saves are written at the right place on Windows, and a full disk is reported to the game instead of a save that only looks written.
- Running out of memory is logged with advice and answered as the Switch would, instead of crashing the game.
- macOS and iOS: the "auto" language follows the system's preferred language instead of always English. The README and the usage message list every run option and the accepted language codes.
- Lifting the game is quicker: each function is disassembled in one go rather than one instruction at a time.

## [0.2.8] - 2026-12-15

- Include the runtime and player-kit fixes integrated on main since the last release candidate.

## [0.2.4] - 2026-12-14

- Fix Windows launchers reporting a complete player kit as incomplete
- Fix a compiler error in the desktop launcher build
- Handle long Windows launcher input and tool paths
- Fix Windows launcher reopening player kit files
- Publish display state only after a successful present
- Recover playback across audio device and queue changes
- Keep the active Android game intact until its replacement is ready
- Recover Android on-device builds and serialize game imports
- Keep settings navigation in focus and consume picture preview presses
- Route Escape to active settings widgets and reset menu state between visits
- Track settings shortcuts in event order and honor binding deadlines
- Keep settings menus usable after resizing, reopening and controller changes
- Fix Vulkan settings menu initialization and format recovery
- Select a compute-capable Vulkan queue from complete device lists
- Use FSR only for supported viewport upscaling
- Synchronize frame readback and skip targets without rendered pixels
- Preserve PNGs through failed replacement and report blocked texture dumps
- Preserve captures when optional logs or output paths are unusable
- Recover audio when the default output cannot start
- Retry SDL audio with the normal buffer when low latency fails to start
- Return Nintendo SDL audio to the preferred output after reconnect
- Adapt audio buffering to larger callbacks and device changes during pause
- Clear paused audio and restart playback with fresh samples
- Keep Nintendo gameplay controls neutral after settings and focus changes
- Expire stale Wii motion sources and preserve sensor activity order

## [0.2.3] - 2026-12-14

### Fixed

- Fixed Windows launchers reporting a complete player kit as incomplete when opening the icon object or another file with an extended-length path.

## [0.2.2] - 2026-12-13

## [0.2.1] - 2026-12-12

### Fixed

- Fixed sharp lighting seams in the opening ruins by zero-filling short vertex streams for non-indexed draws.
- Mouse movement and clicks no longer activate the blue aiming ring. The right-stick pointer is off by default and can be enabled in Controls.

## [0.2.0] - 2026-12-12

### Added

- **AMD FSR 3.1.6** with Native AA, Quality, Balanced, and Performance modes. Temporal upscaling runs before the game draws the HUD. Optional frame generation inserts one frame between game frames when the display refresh rate supports it.
- **Original** in Display settings lets you compare the original presentation with your settings. Options that take effect at launch stay active during the comparison.
- **RecompLauncher and recomp.board support** for the player kits.

### Fixed

- **Lighting and contrast** now use the game’s sRGB render-target views correctly.
- **Internal resolutions and ultrawide rendering** now size the 3D scene to the frame buffer while preserving the game’s dynamic resolution. The effect texture pool is sized from the game’s measured use.
- **Pointer visibility** now follows input, and the pointer stays hidden until used.

## [0.1.1] - 2026-12-12

Fixes from the first playtest of 0.1.0.

### Fixed

- **Crash at high internal resolutions:** the game's 100 MiB pool for effect textures (blur, HDR) is now sized for the frame buffer. Before, 400% at 21:9 ran it dry and the game crashed. The pool stops just under 2 GiB, the most the game can address. Past that, the internal resolution is lowered at start, and the log and the settings menu say so.
- **Black flicker with frame interpolation:** each drawn frame now prepares the scene exactly once. Before, preparing it twice swapped the game's double-buffered GPU data back onto the buffer the previous frame was still drawing from.
- **Crash at a high frame rate without interpolation:** frames that only draw are now prepared too, so their per-frame effect textures are returned.
- **Starting in handheld mode** when the settings say docked.
- **21:9 not filling an ultrawide screen:** a 21:9 or 32:9 setting within 3% of the display's real shape uses the display's exact shape (3440x1440 is 2.39, not 2.33), and the HUD's widening follows it. Fullscreen opens at the monitor's own mode from the first frame.
- **macOS 26:** the game starts. macOS 26 reserves address space at a random place before the game runs, so the guest's memory has moved above it, and the game starts itself again if the system's memory is still in the way.

### Changed

- **Settings that apply while playing:** console mode (docked and handheld switch live, as on the console), HUD placement, sound device and sound latency. Aspect ratio, internal resolution, language, graphics device and speakers still apply at the next start: the game reads them once, at boot.

## [0.1.0] - 2026-12-11

The first release: a Windows download.

### Start

- **The game files, read from your own dumps** (`tools/switch/nsp.py`): PFS0 containers, NCA headers (AES-XTS) and key areas, title keys, AES-CTR sections, BKTR update patches over the base game's RomFS, RomFS listing and extraction, ExeFS extraction. Keys are read from the files you name, each time, and never written anywhere.
- **The modules inspected** (`tools/switch/nso_info.py`): NSO segments (LZ4), MOD0, the dynamic section, symbols and relocations, SDK version strings, and the instruction mix. What the game is made of: [docs/switch-analysis.md](docs/switch-analysis.md). The port is built from the 1.3.0 update, whose `main` is 64-bit with a full symbol table (the base game's is 32-bit).
- **The AArch64 lifter** (`recomp/`, `python -m recomp`): Captain Toad's `main` and `sdk` lift completely to C++ against `nx::CPU` (`runtime/include/nx/cpu.h`): 77,850 functions, 282 MB of C++, 0 unhandled instructions, 93 seconds. The contracts between the lifter, the runtime and its libraries: [docs/runtime-interfaces.md](docs/runtime-interfaces.md).
- **The family's front end** (`host/`): window, Vulkan 1.3, controllers, audio output, data folders (`qilin/<game>`, `TOAD_SAVE_DIR`), capture and post-processing, with their tests; CI on GCC 14, Clang 19, macOS, Windows and the sanitizers.
- **Checks without game files** (`tools/tests/switch_formats_test.py`): the container readers on containers made by the test, and the lifter's emitter on every instruction form the game uses (292). `tools/check_content.py` refuses game files, keys and generated code in a commit.

### Playing

- **The first course plays through to course clear**, from the title screen, on Windows. Every course (128, and the 20 picture pages) loads and plays when started directly with `TOAD_START_STAGE` (`tools/stage_list.py` lists them), with no crash or hang. The courses that drew a black 3D world (the colour-grading volume) and the two that froze on the start wipe are fixed.
- **The console's language and region** (`runtime/src/svc_settings.cpp`): the `set` service answers with the host's language by default, and the language is a setting.
- **NVN on Vulkan, correctness:**
  - textures keyed by a stable id carried in the game's structs, and living as long as their memory pool;
  - the upper-left window origin drawn the right way up;
  - a draw that samples its own render target reads a copy of it;
  - cube views of six-layer arrays (the ambient light);
  - render-target views (mip levels and layers);
  - storage buffers bound at the right offset (the font's glyphs, so menus and tutorials show text);
  - the alpha test (cut-outs);
  - depth clamp (shadow casters near the light) and rasterizer discard;
  - texel writes and reads through the tiling;
  - GPU timestamps;
  - small render targets in CPU-visible memory written back for the game to read (occlusion).
- **Pipelines:** built ahead on worker threads from a manifest, from an on-disk cache, and as graphics pipeline libraries, with dynamic state where the device has it. No draw waits for a pipeline to compile (`TOAD_PIPELINES`).
- **A first start without stutter, on every class of device** (with and without pipeline libraries and dynamic state): no draw skipped and no wait for a pipeline in play, from an empty cache. About 155 pipelines are built at boot in 2-4 s; the rest wait only behind a loading screen. The cache is 4-6 MB.
- **Shaders valid on every device:** under the Vulkan validation layers the attract replay shows no errors. Clip distances within the device's limit; integer vertex formats read through integer inputs (a vertex shader variant per integer-input mask, part of the pipeline key, so the saved pipeline keys are rebuilt once); `shaderImageGatherExtended` and `shaderDrawParameters` enabled where the device has them; new render targets start as zeros; a barrier before the pipeline progress bar's copy.
- **The lifter's NEON forms on the host's vectors** (`runtime/include/nx/simd.h`): FMLA, FMLS, FRECPS, FRSQRTS, FSQRT and TBL on SSE2 (FMA and SSSE3 where the compiler has them) and on NEON, bit-identical to the lane form; short call-heavy functions keep the plain form. The lift takes half the time.
- **Performance:** about 4.7 ms a frame in the first course, unpaced, on a desktop GPU, from about 41.5 ms at the first frame. Contributors:
  - only small targets copied back;
  - each sync waits for its own fence;
  - one submit a frame;
  - staging buffers reused;
  - read-backs from cached memory.
- **Sound:** streamed music plays across its block boundaries without gaps.
- **Sound under load:** the audio frame pump runs at the host's priority for sound (Windows time critical, Linux SCHED_FIFO or nice where allowed, macOS user-interactive), and the game's thread holding the renderer's lock runs at that priority while it holds it. The pump no longer logs or allocates on its own thread. After a hold-up too long to make up it refills the output at once rather than leaving a second gap, and the `audio:` lines say how late the pump was held at most. The output queue adapts its buffer-ahead: 20 ms more each time it runs dry (200 ms at most), 10 ms back after each calm 30 s, never under the latency setting; after running dry it plays again once half its target has gathered.
- **Scene changes without a hitch:** the boot, a course's load and the effects swaps that come with scene changes cost one 60-80 ms frame each, now about 20 ms or less. The NVN objects' types are tagged, so a memory pool going away no longer looks at every object through `dynamic_cast`, and each pool knows its textures. While a game thread waits for its sound thread (`nn::atk`'s command replies, an effect's memory pool attaching), the audio frame pump runs the next frames as soon as the sound thread has answered, up to 20 ms ahead of their time (the `audio:` lines count them as hurried).
- **Even frames:** the pacer's wait for each flip ends on time on a busy host: the thread rises to time critical for the wait and spins its last half millisecond, where a yield had handed the processor away and come back 10-20 ms late. With vsync off or a variable refresh each frame goes to the display at its flip, not as soon as it is drawn. `TOAD_GPU_TIMING` gains `flip_ms`, the time between the game's flips (`game_ms` is when the game finished each frame, which varies with its work).
- **Auto exposure at every frame rate:** `agl::pfx::AutoExposure` adapts once per 60 Hz step at 30, 120 and the other caps, as at 60 (it had adapted once per frame drawn, so 30 fps under-exposed and 120 over-exposed against 60).
- **Input:** two-player seating, the keyboard split between players, stick and recentre motion, and the mouse's right button.
- **Saves:** written so that a crash during a save leaves the previous one intact.
- **Player kit:** lifts `main` with its dispatched list. Messages for a fresh install now say what to do. The README goes from source to playing.
- **Tools for testing and debugging:**
  - `TOAD_START_STAGE`, `TOAD_STUB_REPORT`, `TOAD_CALL_TRACE`, `TOAD_RENDER_DUMP_INPUTS`, `TOAD_GPU_TIMING`, `TOAD_PACING=off` and `TOAD_AUDIO_CAPTURE`/`TOAD_AUDIO_TRACE`;
  - the lifter's optimisations behind options, with a differential test.
- **Builds:** the Windows executable is linked at a fixed base, so the guest's memory reservations succeed every start.
- **Replays that play the same every run:** under `TOAD_REPLAY` the game's threads take turns on the replay clock (`TOAD_REPLAY_THREADS=free` turns this off, for timing).
- **The lifter held to the architecture** (`tools/tests/cpu_semantics_test.py`): a reference model written from the Arm ARM pseudocode (`tools/tests/cpu_ref.cpp`, decoding the instruction word itself) runs against the lifted code for every floating-point, AdvSIMD and flag-setting operand shape the game uses (505), from random and edge-case inputs. It found and fixed: FRECPE / FRSQRTE returned 1 / x and 1 / sqrt(x) instead of the architecture's 8-bit estimates (`nx::frecpe`, `nx::frsqrte`), so the FRECPS / FRSQRTS refinements the game runs on them came out different from the console; SQRSHRN / SQRSHRUN from 64-bit lanes wrapped instead of saturating near the top of the range; FMAX / FMIN returned the wrong operand's NaN. Neither module changes FPCR's rounding, flush-to-zero or default-NaN modes, so nearest-even without flushing is the whole model.
