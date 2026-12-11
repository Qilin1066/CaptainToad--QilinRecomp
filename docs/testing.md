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
| `TOAD_HEADLESS=1` | No window: the Display draws to an image of its own (`qilin::host::Display::Options::headless`). Hashes and shots imply it, because a picture is read back only when headless. |
| `TOAD_WINDOW=<w>x<h>` | The window's size in pixels (headless: the image's, so the pictures are this size; 2520x1080 shows a 21:9 picture whole). |
| `TOAD_SAVE_DIR=<dir>` | The data folder (saves, settings, log). The checker gives each scene a fresh one. |
| `TOAD_AUDIO_CAPTURE=<file.wav>` | The final mix, as the audio renderer hands it to the output, is also written to this WAV file (PCM16, 48 kHz stereo), headless too. Under `TOAD_REPLAY` the renderer is paced by the frames (60 a second of guest time), so the file is as long as the frames it covers. The log gets an `audio:` line a second (the mixer's time, voices, peak, aux underruns, pacing). |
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
course's start demo is over by about frame 250:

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

This leaves one limit. The guest's threads are host threads, so work the game spreads over its own threads can
still interleave differently from run to run. `replay_check.py run --times 2` checks that a scene repeats, and
names the first frame where two runs part.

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
