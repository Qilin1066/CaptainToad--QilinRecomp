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

## Environment

| Variable | What |
|---|---|
| `TOAD_REPLAY=1` or `=<script>` | A deterministic run. The guest's clocks are fixed (below) and the controllers come from the script, or no one presses anything with `1`. The host's controllers, mouse and keyboard are not read. |
| `TOAD_REPLAY_FRAMES=n` | The run ends at frame `n` (or `10s`, 600 frames), once that frame's picture is taken. The program then exits with 0. |
| `TOAD_PICTURE_HASHES=<file>` | Every picture shown is hashed into the file, one line a frame. `1` sends them to the log instead. |
| `TOAD_HASH_FRAMES=<frames>` | Hash only these frames: `all` (the default), or a list of `N`, `A-B` and `every:N` (`1,60,100-200,every:600`). |
| `TOAD_SHOTS=<dir>` | Write PNG files: the script's `shot` lines, and the frames in `TOAD_SHOT_FRAMES=<frames>` as `frame_NNNNNNNN.png`. |
| `TOAD_HEADLESS=1` | No window: the Display draws to an image of its own (`qilin::host::Display::Options::headless`). Hashes and shots imply it, because a picture is read back only when headless. A headless run plays no sound on the computer (SDL's dummy output; `SDL_AUDIO_DRIVER=wasapi`, `pulseaudio` ... to hear it; `TOAD_AUDIO_CAPTURE` records it either way). |
| `TOAD_WINDOW=<w>x<h>` | The window's size in pixels (headless: the image's, so the pictures are this size; 2520x1080 shows a 21:9 picture whole). |
| `TOAD_SAVE_DIR=<dir>` | The data folder (saves, settings, log). The checker gives each scene a fresh one. |
| `TOAD_AUDIO_CAPTURE=<file.wav>` | The final mix, as the audio renderer hands it to the output, is also written to this WAV file (PCM16, in the renderer's rate and channels: 48 kHz, stereo or the 5.1 the game may ask for; the log's `audio: capturing` line says which), headless too. Under `TOAD_REPLAY` the renderer is paced by the guest's clock (60 frames a second), so the file is as long as the frames it covers. The log gets an `audio:` line a second (the mixer's time, voices, peak, aux underruns, pacing). |
| `TOAD_REPLAY_THREADS=free` | The guest's threads run together under a replay instead of taking turns (see "Determinism"). `trace` logs each turn. |
| `TOAD_START_STAGE=<course>` | Boot straight into one course, past the title and the menus: a stage name (`PullUpStage`, the first course of that name), a course id (`3`), or season and stage (`2-60`, for names that repeat such as `GameOverStage`). `list` logs and prints the game's course list and exits. Works on a new data folder or a saved one; after that course the game goes on as usual (a clear leads to the course select). See "Starting a course" below. |

A frame is one present (`nvnQueuePresentTexture`), counted from 1. Frame 0 is everything before the first present.

## Starting a course

`tools/stage_list.py <romfs>` lists the courses from the player's own `SystemData/StageList.szs`, read in place:
course id, season-stage, name, type (normal, bonus, picture, ...) and how many of the stage's archives are in
`StageData` (pictures are book pages with no stage; season 5 is the add-on content). `TOAD_START_STAGE=list` gives the
same list as the running game loaded it.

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
- **Touch** is in touch screen pixels: 0 to 1279 across, 0 to 719 down.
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

What still differs: with threads taking turns, the game itself repeats (the same screens on the same frames, and the
player at the same place every frame), but the 3D pictures do not always match. A run's lighting may differ slightly
over the whole scene (by up to about 26 of 255) for a few hundred frames before it settles. Now and then a lit area
differs by more. The cause is on the renderer's side and not yet found. Menus, the title's 2D frames and the book
repeat exactly, so compare 3D scenes by eye or with a tolerance.

`replay_check.py run --times 2` checks that a scene repeats, and names the first frame where two runs part.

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
replay_check.py run --game build/captaintoad --game-dir <folder with layout.txt> --out <dir>
                    [--save <data folder>] [--only a,b] [--times 2] [--expected <dir>] [--shots]
replay_check.py compare <hashes or dir> <hashes or dir> [--frames 1-100]
replay_check.py bless <out dir> <expected dir>
replay_check.py lint | list
```

Each scene (`replay_scenes.json`) has these keys:

- `frames`: the frame the run ends at.
- `script`: the script's lines.
- `check`: the frames compared with the expected hashes. All frames if it has none.
- `require`: what the run must show without any expected hashes:
  - `frames`: at least that many pictures.
  - `varied`: those frames' pictures have more than one colour.
  - `changes`: not every picture is the same.
- `env`: extra variables, such as `TOAD_LANGUAGE`.
- `after`: start from the data folder another scene left in the same run.
- `timeout`: in seconds.

`run` writes these files into `--out`:

- `<scene>.txt`: the sorted hashes.
- `<scene>.log`: the game's log.
- `<scene>.script.txt`: the script.
- `<scene>.save`: the data folder the scene left.
- `<scene>.shots/`: the PNG files, with `--shots`.

It prints PASS or FAIL for each scene and exits 1 if any scene failed.

**Expected hashes are kept outside the repository**, beside the player's game. They are hashes only, never
pictures. Once a run has been looked at (its `--shots`) and found right, `bless` copies the hashes of each scene's
`check` frames into the expected folder. After that, `run --expected <folder>` holds every later build to them.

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

## Diagnostics in the log

For a problem report or an investigation, these add lines to `captaintoad.log` and stderr (the renderer's, marked, to stderr only: run from a terminal); none but `TOAD_PACING` changes what the game does. `1`, `on`, `true` or `yes` (any case) turns a switch on and `0`, `off`, `false`, `no` or unset turns it off (another value is said on stderr and left off); `TOAD_PACING` is the exception, where `off` or `0` stops the pacing.

| Variable | What |
|---|---|
| `TOAD_TRACE=1` (or `--trace`) | Verbose: every service call (`ipc:`), file opened (`fs:`), SVC, and thread created. Large: for a short run. |
| `TOAD_STUB_REPORT=1` | At the end, a `stub report:` line and one `stub` line for each host function, service command, SVC or applet the game reached that the runtime only answers with a stub, by count. |
| `TOAD_NVN_STATS=1` | The NVN commands recorded and the programs translated, at presents 1, 2, 4, 8, ... |
| `TOAD_RENDER_STATS=1` | The renderer's side (draws, pipelines, uploads), at the same powers of two. stderr only. |
| `TOAD_VK_MEMSTATS=<n>` | Every `n` presents (`1`: 600), the device memory in use and the objects the NVN layer and the kernel keep: a count that only grows over a long run is a leak. |
| `TOAD_GPU_TIMING=1` or `=<file.csv>` | Frame, game and GPU times: a summary (mean, percentiles) every few hundred frames, to stderr only; with a file name also one CSV row a frame. |
| `TOAD_AUDIO_TRACE=1` | The audio renderer's first 4000 commands and updates. |
| `TOAD_INPUT_LOG=1` | Every change of the buttons, as the game is given them. |
| `TOAD_PACING=off` | Presents are not paced to the frame cap (for measuring how fast the game can run, not for playing). |
| `TOAD_CALL_TRACE=<part>,<part>...` | Each call into one of the game's own functions whose symbol contains a part (`call @<frame> <symbol> x0 ... s0 ...`) and its return (`ret`), from frame `TOAD_CALL_TRACE_FROM` (default 0), at most `TOAD_CALL_TRACE_MAX` calls (default 4000). |
| `TOAD_REPLAY_THREAD_REPORT=<frame>` | Under a replay, every guest thread and what it waits for, once that frame is reached (the same report a replay gives by itself when no frame comes for a while). |
| `TOAD_RENDER_TRACE=1` | The presents (each with the draws into its texture since the last, the first 8 and then at powers of two), and the draws into the textures named in `TOAD_RENDER_WATCH=<id>,<id>...` (hex). stderr only. |
| `TOAD_RENDER_NO_CULL=1` | Draws with face culling off (to tell missing geometry from wrongly culled geometry). Changes the picture. |
