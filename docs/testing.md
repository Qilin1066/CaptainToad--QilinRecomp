# Testing without a person: replays, picture hashes, scenes

Each milestone (first frame, title screen, a level playable, DLC) is checked by a script that plays the game with
no one at the controls and compares what it showed with what it showed before. There are three parts:

- `runtime/replay/`: the library (target `toad_replay`, namespace `nx::replay`). It plays input scripts as nn::hid's
  controllers, fixes the guest's clocks, and hashes and saves the pictures shown.
- `tools/check/replay_check.py`: runs the scenes in `tools/check/replay_scenes.json` and checks their hashes.
- The tests, which need neither the game nor a GPU: `toad_replay_test` (C++) and `toad_replay_check_test`
  (`tools/tests/replay_check_test.py`, on a fake game).

The design follows the family's deterministic replays (the Wii QilinRecomps' `*_REPLAY`, `*_PICTURE_HASHES`,
`replay_check.py`, and scenes that start `"after"` another).

## Command line

```
captaintoad --game <folder> --replay <script> --replay-frames 600 --picture-hashes pictures.txt --hash-frames 1,300,600
```

Use `--replay 1` for a deterministic run with no scripted input. `--shots <folder>` writes PNGs, and
`--shot-frames <frames>` can request additional PNGs. Command-line values override the corresponding environment variables.
Use `captaintoad --check-replay <script>` to check a script before starting the game.

## Environment

| Variable | What |
|---|---|
| `TOAD_REPLAY=1` or `=<script>` | A deterministic run. The guest's clocks are fixed (below) and the controllers come from the script, or no one presses anything with `1`. The host's controllers, mouse and keyboard are not read. |
| `TOAD_REPLAY_FRAMES=n` | The run ends at frame `n` (or `10s`, 600 frames). It exits with 0 if every requested capture succeeded, or 1 if a capture failed. |
| `TOAD_PICTURE_HASHES=<file>` | Every picture shown is hashed into the file, one line a frame. `1` sends them to the log instead. |
| `TOAD_HASH_FRAMES=<frames>` | Hash only these frames: `all` (the default), or a list of `N`, `A-B` and `every:N` (`1,60,100-200,every:600`). |
| `TOAD_SHOTS=<dir>` | Write PNG files: the script's `shot` lines, and the frames in `TOAD_SHOT_FRAMES=<frames>` as `frame_NNNNNNNN.png`. |
| `TOAD_SHOT_INDEX=1` | Write a new `shots.csv` in the screenshot folder with one row per published PNG. The native CLI equivalent is `--shot-index on`. |
| `TOAD_SHOT_LIMIT` and `TOAD_SHOT_BYTE_LIMIT` | Limit successful PNG writes or their cumulative encoded bytes. Zero leaves the corresponding budget unlimited. The CLI options are `--shot-limit` and `--shot-byte-limit`. |
| `TOAD_NATIVE=off` or `=check` | The function of the game written by hand (engine-map.md, "Sensors"): the game's own in its place, or both run and compared, with the count in the log. For a report of something not hit: if it stays with `off`, it isn't the cause. |
| `TOAD_HEADLESS=1` | No window: the Display draws to an image of its own (`qilin::host::Display::Options::headless`). Hashes and shots imply it, because a picture is read back only when headless. A headless run plays no sound on the computer (SDL's dummy output; `SDL_AUDIO_DRIVER=wasapi`, `pulseaudio` ... to hear it; `TOAD_AUDIO_CAPTURE` records it either way). |
| `TOAD_WINDOW=<w>x<h>` | The window's size in pixels (headless: the image's, so the pictures are this size; 2520x1080 shows a 21:9 picture whole). The executable's `--window-size` takes precedence. |
| `TOAD_SAVE_DIR=<dir>` | The data folder (saves, settings, log). The checker gives each scene a fresh one. |
| `TOAD_AUDIO_CAPTURE=<file.wav>` | Records the final mix as PCM16 WAV in the renderer's sample rate and channel layout, including headless runs. Pass `--audio-capture <file.wav>` to override this path for one run. During a replay, the renderer follows the guest's clock. The log records the output format and the renderer's timing, voices, peak and auxiliary underruns. |
| `TOAD_REPLAY_THREADS=free` | The guest's threads run together under a replay instead of taking turns (see "Determinism"). `trace` logs each turn. |
| `TOAD_START_STAGE=<course>` | Boot straight into one course, past the title and the menus: a stage name (`PullUpStage`, the first course of that name), a course id (`3`), or season and stage (`2-60`, for names that repeat such as `GameOverStage`). `list` logs and prints the game's course list and exits. Works on a new data folder or a saved one; after that course the game goes on as usual (a clear leads to the course select). `+open` after the course opens and clears every course (in the save too: use a folder of its own), `+best` does the same with every gem, badge and a best time (the book then shows the times, and the courses their clock), `+pixel` makes it a search for Pixel Toad, `+goal` brings the star to the player after five seconds and takes a course without one (a boss) as won after 25, in this course and the later ones, to see what follows; `+goal` alone starts the game as usual. See "Starting a course" below. |

A frame is one present (`nvnQueuePresentTexture`), counted from 1. Frame 0 is everything before the first present.

## Starting a course

`tools/stage_list.py <romfs>` lists the courses from the player's own `SystemData/StageList.szs`, read in place:
course id, season-stage, name, type (normal, bonus, picture, ...) and how many of the stage's archives are in
`StageData` (pictures are book pages with no stage; season 5 is the add-on content). `TOAD_START_STAGE=list` gives the
same list as the running game loaded it.

Pass `--select 2-15` to find one course using the same ID, season-stage or name selection as
`TOAD_START_STAGE`. Use `--type normal --type bonus` to list those course types. Both options work with `--json`.
Use `--archives` to show matching filenames or `--check-archives` to report named courses with no matching files.
Use `--stage-dir <folder>` to include another StageData directory, such as an add-on's. `--archive-paths` shows paths
to every matching copy, including copies with the same filename in different directories.
Use `--season 2 --search temple` to find names containing “temple” in season 2. Repeat `--season` to include more
seasons. `--check-selectors` reports shared course IDs, season-stage pairs, and names, including conflicts with
courses outside the current filter.
`--audit` combines the archive and selector checks in JSON and includes counts by season and type.
It lists matching archive copies across roots. Add `--check-archive-copies` to fail when an archive
appears in more than one root.

`TOAD_START_STAGE` takes over two engine sites, both reached only through vtables (`runtime/game/src/start_stage.cpp`):
the `ProductSequence` Boot nerve's execute, which, once the boot is done, loads what the title would load in the
background (the `Stationed(2nd And CourseSelect)` and `PreloadProduct` resource categories: without them a course
using a preloaded object, such as `BossFire2Stage` or `TruckTempleStage`, never finishes loading), then closes the
screen with the course's start wipe and goes to the Stage nerve; and `ProductStateStage::appear`, which starts the requested course (season made current,
player 1 entered, `GameDataFunction::startStage`). The log says `start-stage: course N (S-T) Name`. With a replay a
course's start demo is over by about frame 250 when the threads run free (`TOAD_REPLAY_THREADS=free`). When the
threads take turns (a replay's default, see "Determinism"), the course is playable only from about frame 450. A sweep
that starts input at frame 300 then presses during the wipe. Start input at about 500 and run about 800 frames, or set
`TOAD_REPLAY_THREADS=free`:

```
TOAD_SAVE_DIR=<fresh dir> TOAD_START_STAGE=PullUpStage TOAD_REPLAY=1 TOAD_REPLAY_FRAMES=600 \
TOAD_SHOTS=<dir> TOAD_SHOT_FRAMES=300,600 TOAD_HEADLESS=1 build/captaintoad --game <game folder>
```

Starting a course does not open it in the save. The course select book fills a page only for a course the save has
open (`CourseBookPageLeft::setPageInfo` shows the course's parts only when `CourseInfoFunction::isOpen` says so, and
hides them otherwise), so after a start on a new data folder the book opens at that course's page with every page
blank. That is the save, not the renderer: use a data folder that has played that far to check the book.

## Input scripts

Each line is one input: when it starts, optionally which player, then the input. `#` starts a comment.

```
120 A                         # frame 120: press A for 12 frames (a fifth of a second)
+30 A B for 20                # 30 frames after the line before: A and B together, held 20 frames
5s lstick 0,1 for 1s          # times in seconds are 60 frames each
2.5s rstick -0.5,0.25
mark:level_start+10 touch 640,360 for 4   # 10 frames after the game reports the mark "level_start"
hash:0123456789ABCDEF ZR      # once a picture with that hash has been shown
+0 p2 connect                 # player 2's controller arrives (p1..p8; only p1 is there at start)
+0 p1 disconnect
60 gyro 0,0.25,-1 for 30      # turning, in turns a second about the Switch's x, y, z
60 accel 0,0,-1               # acceleration in G (at rest: 0,0,-1, lying face up)
60 mouse 4,-1.5 for 60         # the mouse moved, in counts a frame, y down (turns the camera with mouse_camera on)
60 control hide_hud for 30     # one of the program's own controls held: hide_hud, fast_forward
2000 shot title               # TOAD_SHOTS/title.png ("shot" alone: by frame number)
3600 end                      # the run ends here (as TOAD_REPLAY_FRAMES; the earlier of the two wins)
```

- **When:**
  - `N` or `Ns`: at that frame.
  - `+N`: that many frames after the line before started.
  - `mark:name[+N]`: after the game next reports that mark, counted from the line before's start.
  - `hash:<16 hex digits>[+N]`: after the next picture with that hash, also counted from the line before's start.

  No line starts before the line before it, so a script reads top to bottom. A mark or a picture starts one line
  only. On a still screen, the next line waiting for the same hash takes the next frame.
- **Buttons** go by their names on a Pro Controller: `A B X Y L R ZL ZR Plus Minus Up Down Left Right LStick RStick`,
  in any case. The library maps them to the host pad's buttons by hid's `Config::by_position`, so the game sees the
  button named. `ZL` and `ZR` also pull the triggers fully.
- **Sticks** run from -1 to 1, with y up. A left stick past half way also presses the D-pad, as the host's pad layer
  reports it.
- **Touch** is in touch screen pixels, from 0 to 1279 across and 0 to 719 down. Coordinates may have spaces around commas.
- **Motion:** a player whose script has `gyro` or `accel` lines has motion sensors. They give one reading a frame,
  timed at `frame / 60` seconds, at rest unless a line says otherwise.
- **Default hold:** an input is held 12 frames unless `for` says otherwise.
- **Marks** are names the core or the engine hooks give with `nx::replay::mark("level_start")`. A script can then
  wait for the game rather than for a frame count.
- **Shots:** a shot started by a mark, or by a hash with `+0`, is the next frame's picture, because that frame's own
  picture has already been taken by then.

Both parsers check the same lines in `runtime/replay/tests/script_corpus.txt`: the runtime's (C++) and the
checker's (`replay_check.py lint`).

## Determinism

Under `TOAD_REPLAY`, the core takes its clocks from `nx::replay` (`clock.hpp`):

- **System tick** (`nn::os::GetSystemTick`, `CNTPCT_EL0`, SVC GetSystemTick, 19.2 MHz):
  - It starts at 0 and moves on 10 ticks, about half a microsecond, at each reading, so a loop that times itself
    ends.
  - At each present it moves to at least the frame's own time, 320,000 ticks a frame.
  - The game never waits for the wall clock to see time pass, and its readings depend only on what it does.
- **Wall-clock time** (`nn::time`): 1 January 2026 00:00 UTC plus the tick. The calendar is given in UTC.
- **Lockstep:** while pictures are wanted, the guest waits at each present (`on_present`) until the main thread has
  read that frame's picture back and hashed it. Every picture in the file is therefore that frame's own, and a
  `hash:` line starts at the same frame every run.
- **Input:** it is a function of the frame. A poll between presents `N` and `N+1` sees what the script holds at
  frame `N`.

- **Threads take turns** (`runtime/src/guest_sched.cpp`):
  - The guest's threads are host threads, but under a replay only one of them runs at a time. It runs until it waits
    in the kernel: a mutex, a condition variable, an address, an event, a sleep, or a yield. It also stops after 4096
    readings of the tick, so a loop that polls the clock lets the others run.
  - Each present also ends the presenting thread's turn, and the thread sleeps to the next frame's tick. The game's
    main loop may wait for the GPU on the host and never in the kernel; this way its other threads, such as a course
    loading, have the frame's time as they would on the console's other cores. Before it does, the present waits for all GPU work
    so far, so what the shaders wrote back to guest memory (a luminance the game reads for its exposure) appears on
    the same frame every run.
  - The turn then goes to the first thread readied before it. Only the thread holding the turn readies others, so
    the order is the same every run. A course loading on a worker while the main thread draws the wipe therefore
    ends on the same frame every time.
  - While every thread waits, the tick moves on to the first thing waiting on time: a sleep, a timeout, or the
    vsync, which the scheduler signals every 320,000 ticks.
  - The audio pump sleeps a renderer frame (5 ms) on the guest's clock before each frame it renders. A poll of a
    memory pool still waiting to attach or detach sleeps 1 ms, so the thread that settles it gets a turn.
  - A loop that waits on memory without a kernel call (`wfe` and `yield` do nothing here) would keep the turn for
    good. If a turn lasts 30 s of host time, the log names the thread, its call stack and the host function it
    called last. The turn then goes on, and that thread runs beside the others until it next waits. From there the
    run may part from others, and the log says so. If no frame comes for 10 s, the log lists every guest thread and
    what it waits for.
  - A wait on the host, such as the GPU or a picture being read back, keeps the turn.
  - Draws wait for their pipeline (`TOAD_PIPELINES=wait`), and the build-ahead bar is off, so the pictures don't
    depend on how far the compile threads have got.
  - `TOAD_REPLAY_THREADS=free` lets the threads run together as outside a replay. Audio is then paced by the frames,
    and runs can interleave differently.

With threads taking turns, a run repeats exactly on the same computer: the same screens on the same frames, and the same
pictures, those of the 3D scenes too (`--picture-hashes`; four courses of 700 pictures each are compared so after each
round of changes, without a difference). Another graphics card or driver may round differently: compare its pictures with
a tolerance.

`replay_check.py run --times 2` checks that a scene repeats, and names the first frame where two runs part.
`run --json` writes a report with each scene's result, the game exit codes, run times and output paths.

## Picture hashes

Each line has the frame, the hash, the size and the number of colours:

```
00000120 picture 0123456789ABCDEF 1280x720 colors 37
```

- The hash is FNV-1a, 64 bits, over the RGBA8 picture as `Display::read_back` gives it, eight bytes (a
  little-endian word) a step, then any bytes left over one at a time. It is the family's picture hash.
- `colors` counts distinct colours, stopping at 256. It lets a scene require "not a blank screen" without
  expected hashes.

## The checker: `tools/check/replay_check.py`

```
replay_check.py run --game build/captaintoad --game-dir <folder with layout.txt> --out <dir> [--json]
                    [--save <data folder>] [--only a,b] [--times 2] [--expected <dir>] [--shots]
                    [--shot-frames <frames>] [--audio] [--expected-audio <dir>] [--require-audio-signal]
                    [--gpu-timing] [--timing-frames <frames>] [--wall-p95-ms <ms>] [--window-size <width>x<height>]
replay_check.py compare <hashes or dir> <hashes or dir> [--frames 1-100] [--json]
replay_check.py audio <wav> [--require-signal] [--json]
replay_check.py timing <csv> [candidate.csv] [--frames 1-100] [--max-p95-regression-ms <ms>] [--json]
replay_check.py bless <out dir> <expected dir> [--audio] [--dry-run] [--json]
replay_check.py lint [--json]
replay_check.py list [--only a,b] [--json]
```

Use `--scenes <file>` with `run`, `bless`, `lint` or `list` to select a different scene definition file.
Use `captaintoad --check-replay <script> --json` to validate a single script and report the instruction count or parser error.
Each scene has these keys:

- `frames`: the frame the run ends at.
- `script`: the script's lines. Use `script_file` instead to read a separate UTF-8 script. Relative paths start at the scene definition file.
- `check`: the frames compared with the expected hashes. All frames if it has none.
- `require`: what the run must show without any expected hashes:
  - `frames`: at least that many pictures.
  - `varied`: those frames' pictures have more than one colour.
  - `changes`: not every picture is the same.
- `env`: extra variables, such as `TOAD_LANGUAGE`. The checker sets the replay script, frame limit, data folder,
  hash destination, headless mode and screenshot destination.
- `after`: start from another scene's output data folder. When both scenes are selected, the prerequisite runs
  first. If it fails during that run, the checker skips the dependent scene and reports a failure.
- `timeout`: in seconds.

`run` writes these files into `--out`:

- `<scene>.txt`: the hashes in frame order. A run fails if the capture is empty, has malformed lines, or lists a
  frame twice.
- `<scene>.log`: the game's log.
- `<scene>.script.txt`: the script.
- `<scene>.save`: the data folder the scene left.
- `<scene>.shots/`: the scripts' PNG captures with `--shots`. Use `--shot-frames` to write numbered PNGs, including frames that also have a named capture. The checker verifies the numbered files against the captured frames and reports missing files, incomplete headers or endings, and mismatched dimensions.
  Set a scene's `require.shots` to the required shot names without `.png`. This enables capturing the scene's shots
  and fails the replay if one is missing. For statically scheduled shots, the checker also compares its dimensions
  with the corresponding picture hash.
- `<scene>.wav` records the final mix with `--audio`. Repeated runs keep each WAV and report the first audio frame that differs.
- `<scene>.timing.csv` contains renderer timings with `--gpu-timing`. Use `--timing-frames` to select the frames summarized, or `--wall-p95-ms` to enforce a frame-time budget. Both options enable timing capture.
  The frame-to-frame change metric uses consecutive selected wall-time samples and skips gaps and pauses.
  Screenshot validation checks chunk checksums and verifies the decoded scanline lengths and filters
  for the RGB and RGBA PNGs produced by the runtime.

When starting `captaintoad` directly, pass `--gpu-timing run.csv` to record a CSV, `--gpu-timing on` to log summaries,
or `--gpu-timing off` to disable timings for the launch. These values take precedence over `TOAD_GPU_TIMING`.
The standalone `timing` comparison reports changes in timings and counters. Its `--max-p95-regression-ms` budget
requires both CSVs to cover the same selected frame numbers.
Use `--limit-ms wall_ms.max=25` to check an absolute limit on a capture, or
`--regression-ms gpu_ms.p99=2` to cap an increase between captures. Use
`--regression-count submits.total=5` to cap extra submits. These options are repeatable
and comparisons require the same selected frame numbers in both captures.
Use `--frame-metric wall_ms --frame-details 5` to find slow individual frames, and
`--frame-regression-ms gpu_ms=2` to cap the largest increase on matching frames.
The `run` command accepts these budget options too. Point `--expected-timing` at
a previous replay output folder to compare each run with that scene's `<scene>.timing.csv`.
Use `bless --timing` to approve a timing CSV alongside its picture hashes. Use `--dry-run` to
check that the CSV covers the captured frames and preview the destination.

Use `replay_check.py compare a.wav b.wav --audio` to compare saved recordings. Passing two replay output folders compares their canonical scene WAVs.
For picture hashes, `compare --details 5` shows the first five changed or missing frames.
The JSON report counts frame gaps on both sides and changes in hashes, dimensions, and color counts.
Use `compare-shots left.png right.png --json` to measure differences in 8-bit RGB or RGBA screenshots.
Use `--crop X Y WIDTH HEIGHT`, `--threshold <value>`, or `--ignore-alpha` to focus the comparison.
Use `--diff-image <new-file.png>` to save a PNG highlighting changed pixels.
Pass two screenshot folders to pair PNGs by filename and report missing files on either side.
Use `--shot <name.png>` once per desired file, `--max-total-changed-pixels <count>` to limit the total across the selected files, and `--details <count>` to cap the file-by-file output.
Use `bless --shots` to approve a scene's PNGs alongside its picture hashes. Use `run --expected-shots <baseline-dir>` to check each repeat against the approved screenshot folder.
Pass the same `--shot-frames` selection used for the approved run. `--shot-threshold` and `--max-shot-changes` allow controlled differences per channel and per image.
Use `screenshot-sheet <folder> <new.png>` to make one image from a capture folder.
Set the layout with `--columns`, `--tile WIDTH HEIGHT`, `--gap`, and `--background RRGGBB`.
Repeat `--shot <name.png>` to order a subset. JSON output includes pixel coordinates for every image.
Use `--order capture` to follow the replay frame order recorded in the screenshot index.
Use `bless --audio` to approve canonical recording WAVs alongside picture hashes, then `run --expected-audio <dir>` to compare subsequent runs with those recordings.
Use `replay_check.py audio recording.wav` to inspect duration, peak level, and counts of nonzero and full-scale samples for each channel.
The inspection also reports RMS, average sample values, and the first and last active frames per channel.
Use `--signal-floor 32 --min-active-channels 2` to require activity above a chosen PCM16 amplitude in two channels.
Use `run --require-audio-signal` to require at least one nonzero sample per run. The tool keeps the WAV and reports each channel's levels.
Specify `--audio-tolerance 2` with `compare --audio` or `run` to allow differences of up to two PCM16 sample units.
Use `compare --audio --audio-window LEFT_START RIGHT_START COUNT` to compare equal-length spans from 1-based frame positions.
Add `--details` to report changed samples by audio frame and channel, or `--max-audio-changes` to enforce a total changed-frame budget.
Use `audio --max-gap-frames` to check silence between active samples and `--max-rail-samples` to check full-scale samples per channel.
The comparison reports sample values by channel at the first offending frame.

It prints PASS or FAIL for each scene and exits 1 if any scene failed.

**Expected hashes are kept outside the repository**, beside the player's game. They are hashes only, never
pictures. Once a run has been looked at (its `--shots`) and found right, `bless` copies the hashes of each scene's
`check` frames into the expected folder. After that, `run --expected <folder>` holds every later build to them.
Use a different directory for the baseline and `--out`. If any selected scene lacks an explicitly checked frame
or fails a picture requirement, `bless` rejects the approval. Add `--dry-run` to preview the approval without writing files.
Use `timeline <script> --end-frame 600` to inspect the scheduled player and frame for each instruction.
Mark and picture triggers have an earliest possible frame until the game supplies the event.
`lint --strict-schedule` flags scene instructions and picture checks that extend past the effective end.
Use `run --dry-run --json` to see the command, scene order, starting profiles, timeouts, and baseline paths
without launching the game. Add `--with-dependencies` to run or list all prerequisites of the selected scenes.
Use `run --write-report` to save completed scene and run results alongside the captures.
Use `run --junit <new.xml>` to export scene results for CI. Use `inspect --verify --junit <new.xml>` to include
separate checks for the saved artifacts.
Use `compare-reports <baseline-dir> <candidate-dir>` to find missing scenes and changed outcomes in saved reports.
Add `--hashes` to compare corresponding repeats, `--verify` to check both sets of artifacts, or
`--max-slower-percent` to limit the increase in median wall time. Use `--only` for a named subset.
Use `bundle <report-dir> <new.zip>` to package a saved report and its verified capture files. Use `--only`
for a scene subset, `--dry-run` to list the archive members, or `--max-bytes` to cap the uncompressed size.
The bundle contains report artifacts such as logs, hashes, screenshots, timing and audio. It excludes starting profiles and saves.
Use `inspect-bundle <archive.zip> --json` to check the member inventory and scene outcomes without unpacking.
Add `--verify` to revalidate the stored capture contents, `--max-bytes` to limit uncompressed data, or
`--require-passed` to make an unsuccessful scene fail the command.
Use `run --times 4 --jobs 2` to run two repeats of each scene concurrently. Scenes still run in dependency order,
and reports list the repeats in numerical order. Shared machine load can affect timing measurements.
Use `run --save-only` to copy save folders, pending import files, and settings without the rest of the profile.
Add `--max-profile-bytes <count>` to limit copied input data per repeat. Dry runs inventory existing inputs for
these options. Guarded copies reject redirected files and folders.
Add `run --shot-index` to record each screenshot's replay frame, dimensions, picture hash, and naming mode.
The checker verifies the index against the captures and available picture hashes, including when inspecting a saved report.
New indexes also record the encoded byte count and CRC-32 so the checker can detect a valid PNG substituted for the original capture.
Use `run --shot-limit <count>` or `--shot-byte-limit <bytes>` to cap screenshot capture per repeat. A run that
exceeds a limit fails and keeps the screenshots and hashes it completed.
Use `log <capture.log> --json` to summarize replay completion, waits, missing pictures, fatal errors, and stub calls.
Use `run --diagnose-log` to attach those diagnostics to repeat results or `--require-clean-log` to also check
for a completion marker, unfinished script lines, and capture errors.
`inspect <output-dir> --verify` reads the report and checks recorded hashes, screenshots, WAVs, and timing files.
The report uses artifact names relative to the output directory, so it can move with the captures.

The milestone scenes are:

| Scene | Milestone | Passes when |
|---|---|---|
| `boot_first_frame` | M4, first frame | a picture is presented (frame 1) |
| `title_screen` | M6, title screen | 1,800 frames (30 s), the last one not blank, the pictures changing |
| `file_select` | M6/M7 | past the title with A, the menu 5 s later not blank |
| `first_level_start` | M7, a level playable | after `file_select`: on into the first level, the stick pushed, the picture not blank |

Their frame counts are first guesses. As each milestone is reached, look at its shots and tune the timings. Where
the engine hooks can report a point (`mark`), or a screen has a stable hash, use that in place of a frame count.

## The core's side (integration)

`nx/replay/replay.hpp` lists the calls:

- **Start-up:**
  - `start_from_env()`; a headless Display when `headless()`.
  - When `active()`: `hid::set_pad_source(pad_source())`, with hid's `stick_pointer` and `mouse_gyro` turned off so
    that the script's R and RStick reach the game.
  - `attach_display()` once the main loop runs.
- **Clocks:** the system tick and `nn::time` from `system_tick()` and `posix_seconds()` when `active()`.
- **Present:** `on_present()` after `nx::render::present` in `nvnQueuePresentTexture`.
- **Main loop:** after `nx::render::pump()`, call `shown(nx::render::presented(), [&] { return display.read_back(); },
  width, height)`. Exit with 0 once `finished()`.

## Under AddressSanitizer

`-DQILIN_SANITIZE=address` builds everything but the lifted code with AddressSanitizer (`QILIN_SANITIZE_LIFTED=ON`
takes that too). On Windows the game itself needs clang-cl, and its start needs the console's fixed addresses kept free
of the sanitizer's shadow memory: from a developer prompt,
`python tools/check/asan_game.py build-asan/captaintoad.exe --game <game folder> --replay <script> --replay-frames 600`.
An exit code of 0 is a run without a finding. (clang-cl reports a false access violation where a C++ exception is caught
in an instrumented function; a build with MSVC's own compiler, which can't take the lifted code, doesn't.)

## Diagnostics in the log

Use `--check-pipeline-file <file> --json` to inspect a saved driver cache or journal without initializing Vulkan.
For a journal the report includes the intact prefix and the number of records rejected after it.
`--check-pipeline-manifest <file> --shader-pack <file>` checks whether the pack contains each referenced shader
under the expected stage. `--merge-pipeline-manifests <new-file> <input>...` combines manifests in input order
and deduplicates programs, states and draws.

For a problem report or an investigation, these add lines to `captaintoad.log` and stderr (those marked "stderr only" show in a terminal alone); none but `TOAD_PACING` changes what the game does, and none but `TOAD_RENDER_NO_CULL` what it draws. `1`, `on`, `true` or `yes` (any case) turns a switch on and `0`, `off`, `false`, `no` or unset turns it off (another value is said on stderr and left off); `TOAD_PACING` is the exception, where `off` or `0` stops the pacing.

| Variable | What |
|---|---|
| `TOAD_TRACE=1` (or `--trace`) | Verbose: every service call (`ipc:`), file opened (`fs:`), SVC, and thread created. Large: for a short run. |
| `TOAD_STUB_REPORT=1` | At the end, a `stub report:` line and one `stub` line for each host function, service command, SVC or applet the game reached that the runtime only answers with a stub, by count. |
| `TOAD_NVN_STATS=1` | The NVN commands recorded and the programs translated, at presents 1, 2, 4, 8, ... |
| `TOAD_RENDER_STATS=1` | The renderer's side (draws, pipelines, uploads), at the same powers of two. |
| `TOAD_RENDER_RECORD=<file>@<present>:<frames>[:<MiB>]` | Writes what the renderer is given in those frames, with the memory it reads, to a file (900 MiB at most unless said), which `toad_replay_bench` plays without the game to measure the renderer. It holds parts of the game: never pass it on. |
| `TOAD_VK_MEMSTATS=<n>` | Every `n` presents (`1`: 600), the device memory in use and the objects the NVN layer and the kernel keep: a count that only grows over a long run is a leak. |
| `TOAD_SLOW_FRAMES=<ms>` | For each picture that takes longer, once: every thread of the game, whether it runs or waits, and what it called last. |
| `TOAD_LONG_FRAMES=<ms>` | The log says of each picture that came more than this after the one before (50 unless set; 0: never) where the time went: what the game's thread and the picture thread worked and waited for, single long waits of any thread (files by name, the save, the graphics driver, pipelines), page faults, and how busy the computer was. At most one line a second and 60 a log; the number of them at the end. |
| `TOAD_CRASH_DUMP=1` | Windows: a crash also writes `captaintoad.dmp` (every thread's stack and registers) into the data folder, for a debugger. It can hold folder names, the user's too: look before passing it on. |
| `TOAD_GPU_PASSES=1` | The graphics card's time by pass (size, targets and formats), the dearest first: a mean over 256 frames. |
| `TOAD_GPU_TIMING=1` or `=<file.csv>` | Frame, game and GPU times: a summary (mean, percentiles) every few hundred frames; with a file name also one CSV row a frame. |
| `TOAD_AUDIO_TRACE=1` | The audio renderer's first 4000 commands and updates. |
| `TOAD_INPUT_LOG=1` | Every change of the buttons, as the game is given them. |
| `QILIN_GAME_PRIORITY=off` | The threads that make the picture get no higher priority than other programs', whatever the setting `game_first` says, and those of the game's sound neither (to compare on a busy computer, or when something else has to come first: a recorder on two processor cores drops pictures behind the game unless its own priority is above normal). They get none anyway while the game is paused or another window is in front. |
| `TOAD_PACING=off` or `off@<present>` | Presents are not paced to the frame cap, from that present on (for measuring how fast the game can run, not for playing; a course loads by the clock, so start at about 400). |
| `TOAD_CALL_TRACE=<part>,<part>...` | Each call into one of the game's own functions whose symbol contains a part (`call @<frame> <symbol> x0 ... s0 ...`) and its return (`ret`), from frame `TOAD_CALL_TRACE_FROM` (default 0), at most `TOAD_CALL_TRACE_MAX` calls (default 4000). |
| `TOAD_REPLAY_THREAD_REPORT=<frame>` | Under a replay, every guest thread and what it waits for, once that frame is reached (the same report a replay gives by itself when no frame comes for a while). |
| `TOAD_READ_AHEAD=0` | The game's files aren't read before it asks for them (`runtime/src/read_ahead.hpp`), and nothing is learned of their order. |
| `TOAD_KEEP_BUFFERS=0` / `1` | Whether vertices, indices and constants the game doesn't write again stay on the graphics card instead of being copied each frame (`runtime/render/src/kept_buffers.hpp`): on on Windows, off elsewhere until it has been tried there. |
| `TOAD_MEMORY_AHEAD=0` | The memory for a course's textures is asked for when they are first drawn, not while they arrive (`runtime/render/src/memory_ahead.hpp`). |
| `TOAD_PRESENT_COPY=1` | Shows a copy of the window texture, as before the texture itself was shown: to rule that out when a picture is wrong. |
| `TOAD_RENDER_TRACE=1` | The presents (each with the draws into its texture since the last, the first 8 and then at powers of two), and the draws into the textures named in `TOAD_RENDER_WATCH=<id>,<id>...` (hex). stderr only. |
| `TOAD_RENDER_DUMP=<id>@<present>[:<level>[/<layer>]]` | Dump a texture to `TOAD_RENDER_TRACE_DIR`. An explicit level selects all its layers unless a layer is supplied. |
| `TOAD_RENDER_DUMP_BYTES=<bytes>` | Set the total texture readback allowance per present. The default is 256 MiB. |
| `TOAD_RENDER_NO_CULL=1` | Draws with face culling off (to tell missing geometry from wrongly culled geometry). Changes the picture. |
