# Changelog

All notable changes to this project are recorded here, newest first. Past entries are never rewritten.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning](https://semver.org/spec/v2.0.0.html):

- **0.x.y** while the recompilation is being built. A **minor** bump (0.**x**) is a milestone, for example the game starting. A **patch** bump (0.x.**y**) is a fix.
- **1.0.0** will be the first build that plays Captain Toad: Treasure Tracker end to end.

Each release is a git tag (`vX.Y.Z`) with a matching GitHub release. The version is set once, in `project(... VERSION ...)` in `CMakeLists.txt`.

## [Unreleased]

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
