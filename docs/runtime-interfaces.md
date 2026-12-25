# Runtime interfaces

The contracts between the parts of the port: the lifter's output, the runtime core, and the libraries the core
calls (graphics translation, audio, the player kit). Each part codes against what is written here; a change to a
contract changes this file first.

C++23 everywhere outside the generated code, in the family's style. Runtime code (anything the game's process
runs) uses no `std::format`, `std::print` or `std::jthread` (macOS 10.15). Warnings: `qilin_warnings`
(`-Wall -Wextra -Wpedantic -Wshadow`, `-Werror` in CI; `/W4 /WX` with MSVC).

## 1. The lifter and the generated code

`python -m recomp <module> <out dir> --name <main|sdk> --base <address> [--dispatched <file>]` (Python 3.12,
`capstone`, `lz4`) writes, per module (for `main`, `--dispatched runtime/game/data/v130_dispatched.txt`: direct calls
to the functions the engine hooks take over go through the dispatch table):

| File | What |
|---|---|
| `funcs.h` | `NXB`, the module's load address, and a declaration of every function |
| `code_NNN.cpp` | the functions, `void <module>_XXXXXXXX(nx::CPU& c)`, about 12,000 instructions per file |
| `table.cpp` | `nx::ModuleInfo` (`runtime/include/nx/module.h`): functions by offset, relocations, symbols, init arrays, segments |
| `report.txt` | coverage: unhandled instructions (0 for Captain Toad 1.3.0), unresolved indirect branches |

Optimisations of the generated code (`recomp.emit.Options`), on by default, each one turned off with
`--no-<name>` and all of them with `--plain` (every register in `nx::CPU`, the form to compare against when one is
suspected):

| Option | What |
|---|---|
| `--locals`, `--vlocals`, `--flags-locals` | X, V registers and NZCV in C++ locals (`recomp/locals.py`); `nx::CPU` is brought up to date before calls and returns with the registers changed since, and read back after calls |
| `--trust-abi` | callees keep x19-x29, SP and d8-d15 and do not read what they do not take as arguments, except the functions `recomp/abi.py` finds that do not. With `--vlocals`, v8-v15 stay in locals across a call with all 128 bits, where AAPCS64 only promises the low 64 (d8-d15): the caller keeps its own upper halves, and a callee's changes to them are not seen after its return. Code that follows the calling convention cannot tell, since it may not rely on the upper halves after a call; nothing saves or restores them |
| `--lazy-flags` | a compare or flag-setting instruction whose flags only feed the next condition keeps its operands; the condition is computed from them (`a < b`) |
| `--fast-fp` | `nx::fma` for fused multiply-adds (no library call on x86 without FMA), float to integer conversion without `std::trunc` |
| `--call-heavy-plain` | functions with fewer than 12 instructions per call keep the registers in `nx::CPU`: there the locals cost more in host register saves around the calls than they gain |
| `--simd` | the single-precision vector FMLA, FMLS, FRSQRTS, FRECPS, FSQRT and one-register TBL through `runtime/include/nx/simd.h`: native NEON on arm64, SSE2 on x86-64 (FMA, SSSE3 when the build enables them), the same bits as the lane form (`tools/tests/simd_check.cpp`) |
| `--inline-dispatch` (off unless asked) | `blr`/`br` through `nx::call_inline`: the table of `nx::dispatch_modules[0]` looked up in place, `nx::call` for everything else; the runtime fills `nx::dispatch_modules` when it loads the modules |

The generated code is the same machine behaviour either way: `tools/tests/lifter_opt_test.py` runs every instruction
form and flag sequence both ways on random states and compares, and `tools/bench/` (`lift_bench.py`, `bench_main.cpp`,
`sample.py`) does the same for chosen and random functions of the game, and times them.
Pass `--json` to retain individual benchmark timings, interrupted recipe indices, and a summary.
Use `sample.py compare baseline.json candidate.json` to compare optimized timings with matching recipes.
`--max-total-regression` and `--max-function-regression` set percentage budgets for the comparison.

Bases: `main` at `0x4000000000`, `sdk` at `0x4010000000` (the reference layout; `NX_BASE`, below, moves both
together per host). The generated code is C++ and is compiled as C++23 with `-O2` (MSVC: Clang only; it uses GNU
extensions). It is derived from the game: it never enters the repository and only the runtime owner's build links
all of it (about 280 MB of source for `main` and `sdk`).

## 2. Guest CPU and memory (`runtime/include/nx/cpu.h`)

- `nx::CPU`: `x[32]` (`x[31]` is SP), `v[32]` (`nx::V128`), the flags `nf zf cf vf`, `fpcr`, `fpsr`, `tpidr`,
  `tpidrro`, the exclusive monitor. One per guest thread.
- **Guest addresses are host addresses.** Modules, heap, stacks and TLS live in reserved ranges at fixed host
  addresses (`NX_BASE`: `0x40_0000_0000`, on Apple hosts `0x3_0000_0000`). A guest pointer is cast to a host pointer
  as it is; both sides are little endian, so nothing is swapped.
- Calling convention for host code that the guest calls: arguments in `c.x[0..7]` (integers, pointers) and
  `c.v[0..7]` (floats: `c.v[n].f32[0]`, `c.v[n].f64[0]`); results in `c.x[0]` / `c.v[0]`. A struct returned by
  value larger than 16 bytes is written through `c.x[8]`.
- `nx::call(CPU&, uint64_t target)`: runs guest code at `target` (or the host function bound there) on `c`.

**Libraries other than the runtime core (graphics, audio) do not take `nx::CPU&`.** They take host pointers, sizes and
plain structs; the core turns guest arguments into those. That keeps them testable without the game and without
generated code.

## 3. HLE: host functions for the game's imports (`runtime/include/nx/runtime.h`)

`main` imports 455 symbols (docs/switch-analysis.md). The loader binds each import to a host function when one is
registered under its exact (mangled) name, else to the `sdk` module's lifted definition.

```cpp
void nn_os_LockMutex(nx::CPU& c) { lock(reinterpret_cast<MutexType*>(c.x[0])); }  // nn::os::LockMutex(MutexType*)
NX_HLE("_ZN2nn2os9LockMutexEPNS0_9MutexTypeE", nn_os_LockMutex);
```

- `NX_HLE(symbol, fn)` registers at static-initialisation time; `nx::hle_lookup(name)`, `nx::hle_address(name)` (an
  address the guest can call; unknown names get a logging stub) are what the loader and the NVN proc table use.
- Registrations live with the subsystem they belong to (`runtime/src/hle_<area>.cpp`); the runtime owner keeps the
  registry, the loader and the dispatch.
- NVN: `nvnBootstrapLoader` and `nvnDeviceGetProcAddress` answer proc names from the same registry, so an NVN
  function is registered like any other: `NX_HLE("nvnQueueSubmitCommands", ...)`.

## 4. Graphics translation library: `runtime/gpu/` (target `toad_gpu`, namespace `nx::gpu`)

Pure functions with tests; it owns no Vulkan device, no window and no threads. The NVN layer (runtime core) owns
Vulkan and calls:

| Function | In | Out |
|---|---|---|
| `translate_shader` | Maxwell (GM20B) program bytes as NVN gives them (control header + code), the stage, the constant-buffer and texture-handle conventions | SPIR-V words and a reflection record: inputs, outputs, uniform/storage buffers, textures, images and their bindings |
| `deswizzle` / `swizzle` | block-linear source, width, height, depth, bytes per texel or block, block height/depth (log2), GOB layout | linear rows (and back) |
| `decode_astc`, `decode_bc` | compressed blocks, block size, dimensions | RGBA8 (or RGBA16F for BC6H), for hosts that cannot sample them |
| `vk_format` | an NVN format (`NVNformat`) | the Vulkan format, its block size and bytes, its swizzle, whether the host must decode it |

Shader translation may run ahead of time (a build step over the extracted RomFS's shader archives) or at run time;
the API is the same. A build-time .NET tool is acceptable if CI provides .NET; the runtime itself does not depend on
.NET.

### 4a. The renderer's pipelines (`runtime/render/include/nx/render/pipelines.hpp`)

The renderer (target `toad_render`) builds every pipeline the game's draws need. On any device, no draw is
skipped, and in play no draw waits for a compile: what can't be ready is built while the game boots or loads,
behind its loading screens. Four things make that so:

- **Fewer pipelines.** Whatever the device can set per draw is left out of the pipeline:
  - Vulkan 1.3's dynamic states;
  - with VK_EXT_extended_dynamic_state3, blending, logic op, polygon mode, alpha to coverage, clip depth and
    topology;
  - with VK_EXT_vertex_input_dynamic_state, the vertex layout.

  On such a device there is about one pipeline per program and target format.
- **Built ahead.**
  - `runtime/render/data/pipelines.manifest` is built into the renderer. It is a list of the game's programs
    (named by their shader keys) and the states they are drawn with. It holds no shader code and no game data.
    The states are recorded from replays (`TOAD_PIPELINE_MANIFEST_OUT`). The programs are those, plus every
    program the game's shader archives pair stages into (`tools/gpu/shader_archives.py programs`).
  - At start, the manifest's states, this machine's own record and every compute program are built on all cores
    but one, while the game boots, with a progress bar along the bottom of the picture.
  - The game creates all of its programs as it boots (about 5,350 distinct ones). Nothing is built for them then
    beyond the manifest and this machine's record. A state neither holds is built at its first draw, which comes
    behind a loading screen and waits for it there. So the cache grows only with what is played.
  - `unseen` (`TOAD_PIPELINE_UNSEEN=1`) builds every program the manifest names at start instead, in the
    background (about 3,300 programs: tens of seconds and some 70 MB of cache).
- **Kept.** Two files in `<data folder>/pipelines`, named by the device's UUID, carry the work to the next start:
  - `.cache`: the VkPipelineCache. A header names the device and the driver, and gives the file version and a
    checksum.
  - `.keys`: a record of every pipeline state used, under these dynamic states.

  A damaged file, another driver's, or one made under other dynamic states is set aside and written whole again.
- **Never skipped, no wait in play.** A draw whose pipeline isn't built yet is handled in this order:
  1. With the library and the program's stages built, it is linked on the spot (no compile).
  2. While the game loads (the build at start runs, a program was created in the last `load_frames` frames, or
     one is still being built for), the draw waits for it: behind the loading screen, unseen.
  3. In play, its pipeline is compiled first in line on a worker, and the draw uses the built pipeline of the
     same program that is closest. That one may differ in blend factors, logic op and alpha to coverage only,
     never in which targets blend or which channels are written.
  4. If there is none, the draw waits for its own (counted as a wait in play), and the record has it built
     ahead at the next start.

Whoever owns these calls them:

| Call | Who | When |
|---|---|---|
| `set_pipeline_options` | settings | before `attach`. `missing`: `closest` (the default), `skip` or `wait` (every draw waits for its pipeline: for tests that compare a single frame's pixels); `dynamic_state`; `manifest`, `manifest_file`, `manifest_out`; `unseen`; `load_frames`; `progress_bar`; `disk_cache`; `threads`, `prebuild_threads` |
| `use_shader_pack(&pack)` | the NVN layer, once it has opened `shaders.pack` (the pack must outlive `detach`) | any time; starts the build ahead. `prewarm_modules` makes a module for every program of the pack too |
| `pipeline_prebuild()` | overlay, loading screen | the build ahead's progress: done, total, running |
| `pipeline_stats()` | overlay, logs | counts and times: pipelines built, waited for, skipped, stood in, linked at the draw, built ahead; frames that waited and the worst frame; the manifest's states resolved; the cache's load and save |

These environment variables override the options:

| Variable | Values |
|---|---|
| `TOAD_PIPELINES` | `closest`, `skip` or `wait` |
| `TOAD_PIPELINE_CACHE` | `0` |
| `TOAD_PIPELINE_LIBRARY` | `0` |
| `TOAD_PIPELINE_DYNAMIC` | `0` |
| `TOAD_PIPELINE_PREWARM` | `0` |
| `TOAD_PIPELINE_MANIFEST` | `0` or a file |
| `TOAD_PIPELINE_MANIFEST_OUT` | a file: record this run's states into it, merged with what it holds |
| `TOAD_PIPELINE_UNSEEN` | `1`: build every program the manifest names at start |
| `TOAD_PIPELINE_LOAD_FRAMES` | `n`: frames after the game last created a program that still count as its load |
| `TOAD_PIPELINE_THREADS` | `n` |
| `TOAD_PIPELINE_PREBUILD_THREADS` | `n` |
| `TOAD_PIPELINE_MODULES` | `1` |
| `TOAD_PIPELINE_PROGRESS` | `0` (needed for pixel-hash comparisons while the build ahead runs) |

The host enables each optional extension only where the device has it, and an environment variable turns each one
off, to stand in for a device that lacks it:

| Extension | Turned off by |
|---|---|
| VK_EXT_graphics_pipeline_library | `QILIN_NO_GPL=1` |
| VK_EXT_extended_dynamic_state3 | `QILIN_NO_DYNAMIC_STATE3=1` (all of it); `QILIN_NO_DYNAMIC_BLEND=1` (its blending only) |
| VK_EXT_vertex_input_dynamic_state | `QILIN_NO_VERTEX_INPUT_DYNAMIC=1` |

Turning all of them off leaves a Vulkan 1.3 core device.

## 5. Audio library: `runtime/audio/` (target `toad_audio`, namespace `nx::audio`)

The audio renderer's server side: what `nn::audio` asks `audren:u` for. The runtime core registers the `nn::audio`
imports (or the service) and calls:

```cpp
struct RendererParams { /* sample rate, sample count, mix buffers, sub mixes, voices, sinks, effects,
                           splitters, performance frames, revision: nn::audio::AudioRendererParameter */ };
size_t work_buffer_size(const RendererParams&);
class Renderer {
public:
    explicit Renderer(const RendererParams&);
    // The game's update block in, the renderer's out (the RequestUpdate format, revision-checked).
    // Wave buffers, ADPCM contexts and mix buffers are referenced by guest address = host address.
    uint32_t request_update(std::span<const uint8_t> in, std::span<uint8_t> out, std::span<uint8_t> performance);  // nn::Result
    // One audio frame (sample_count frames) of the final mix, interleaved, for the device sink.
    void render(std::span<int16_t> out, int channels);
};
```

PCM goes to the family's audio output (`host/include/qilin/host/audio.hpp`); the core connects the two. No `nx::CPU`
in the library.

## 5a. Input: `runtime/hid/` (target `toad_hid`, namespace `nx::hid`)

`nn::hid` (Npad styles and states, touch screen, six-axis, vibration) and `nn::nfp` answered as "no amiibo". Its
`NX_HLE` registrations live in the library (they take `nx::CPU&`, section 3); the state behind them comes from the
family's pad layer (`host/include/qilin/host/pad.hpp`, `display.hpp`) through a plain interface the core sets once:

```cpp
struct PadSource {
    virtual ~PadSource() = default;
    virtual qilin::host::PadState pad(int player) const = 0;
    virtual bool touch(float& x, float& y) const = 0;
    virtual void rumble(int player, float lo, float hi) = 0;  // amplitudes 0..1
    // With defaults (none / not available):
    virtual std::vector<qilin::host::MotionReading> take_motion(int player);
    virtual bool connected(int player) const;
    virtual bool mouse(float& x, float& y, bool& left, bool& right) const;
    virtual bool focused() const;
    virtual bool split(qilin::host::PadState& keyboard, qilin::host::PadState& controller) const;
};
void set_pad_source(PadSource*);
```

What the game reads, and how it's answered:

- **Npad.** `sead::NinJoyNpadDevice::calc` polls No1..No8 and Handheld each frame: `GetNpadStyleSet`, then the
  style's `GetNpadStates` (16 deep), the six-axis handles and states (16 deep, both Joy-Con of a pair). One player
  (`al::NpadController` "any controller" mode) takes styles FullKey, Handheld and JoyDual (0x7).
- **Touch.** `al::PadTouchDevice::calc` reads `GetTouchScreenState<1>`. The mouse's left button over the picture
  (letterbox-aware: the display's picture placement) is a finger at 1280x720; a real touch screen's finger first;
  the right-stick pointer (handheld) with a button touches, and the settings menu's overlay draws it.
- **Six-axis.** `al::PadGyroAddon::tryUpdateGyroStatus` reads the newest state's `direction` matrix and angular
  velocity (the gyro pointer and the gyro cameras: `kp::getPadGyroPose`, the Truck/minecart camera). A controller's
  SDL sensors are converted to the Switch's frame (x right, y away from the player, z out of the face; G and turns
  per second; the accelerometer reports gravity's direction, -1 G on z lying face up) and fused (gyro integrated,
  drift pulled to gravity). Without sensors: the mouse with its right button held, the right-stick pointer docked,
  or (single Joy-Con styles) the right stick. The recentre control (`kPadRecentre`) faces the sensor ahead again.
  The console's own seven-six-axis sensor (Labo VR, `vr::sixaxis`) is level and still.
- **Two players.** `SharedPlayDirector::setEnableSharedPlay` sets hold Horizontal, styles JoyLeft|JoyRight (0x18)
  and single assignment on No1 and No2; `ControllerConnectChecker::showControllerSupportApplet` then asks the applet
  for exactly two (permit pair off, single mode off). With Handheld not allowed the players sit on No1 on (the
  applet's "take them off the console"); No1 single is a left Joy-Con and No2 a right one (as a pair split, which
  `kp::assignControllerPorts` expects). Two host controllers are the two players; one controller and the keyboard
  split (`Config::keyboard_player`: the keyboard is player one); fewer and the applet is cancelled
  (`kResultControllerSupportCanceled`), which `SharedPlayDirector::reportAppletFailure` turns back to one player.

Events and other `nn::os` objects the library needs are created through the guest's own functions:
`nx::call(c, nx::hle_address("<mangled nn::os symbol>"))`.

Unit tests drive it with a fake `PadSource` and a `nx::CPU` made in the test.

## 5b. Engine hooks and fonts: `runtime/game/`, `runtime/font/` (targets `toad_game`, `toad_font`)

- `runtime/game/`: per-version hook tables of the game's engine (frame pacing, resolution, aspect), **by symbol
  name** (main has a full symbol table: `nx::find_symbol("_ZN2al15GameFrameworkNx10procFrame_Ev")`), resolved at
  load; addresses only where a symbol does not reach.
- `runtime/font/`: `nn::pl` shared fonts (`GetSharedFontAddress/Size/LoadState`, from a font file the player
  provides or a free fallback) and, if the lifted `nn::fontll` is not kept, its host replacement.

## 5c. Frame pacing: `runtime/pacing/` (target `toad_pacing`, namespace `nx::pacing`)

When the game's frames happen and how much game time each covers (`nx/pacing/pacing.hpp`; pure arithmetic tested on
a simulated clock, plus a little shared state). No `nx::CPU`, nothing of the host's.

- **The guest's 60 Hz.** The console's display refreshes at 60 Hz and the game waits each frame for either the
  vsync event (`sead::GameFrameworkNx::waitVsyncEvent_`) or its NVN window's next texture
  (`sead::DisplayBufferNvn::waitAcquireDone`), which the display hands back as it flips. The core emulates both:
  `hle_vi.cpp`'s vsync thread runs `run_vsync` (a drift-free `VsyncClock`; ticks missed while held up are skipped,
  never signalled in a burst), and `nvnQueuePresentTexture` calls `pace_present` after `render::present`, which
  waits for the frame's flip (`PresentPacer`: 60 Hz over the window's present interval, as
  `nvnWindowSetPresentInterval` and the window builder set it through `set_present_interval`). A present later than
  its flip goes at once and the flips go on from it, so a host just short of the rate is not halved. The game sees
  60 Hz whatever the host's display does; nothing depends on the host's refresh.
- **The frame cap** (`nx::game::Settings::frame_rate`; `set_settings` passes it on with `set_frame_rate`). At 60 a
  frame is a step whatever the clock's jitter, and makes one or two more only once the game is a whole step behind the
  clock (`CatchUp`): a host that makes 45 frames a second plays at the game's speed, not in slow motion. At any other rate (30, 120, 144, 240, `kUnlockedFps` = 1000) the vsync
  event and the flips run at the cap, and the engine hooks give each frame the 60 Hz steps its time covers
  (`Stepper`): a frame's time is snapped to the cap's grid, so 30 is exactly two steps a frame, 144 exactly 60 steps
  in 144 frames, with no drift against the wall clock. Unlocked: no flip wait and no grid (the host's vsync and the
  renderer's frames-ahead limit hold it; the steps follow each frame's measured time). With a known fixed-refresh
  display (`set_display`) and host vsync, a stepping cap above the refresh becomes the refresh, and one within half a
  percent of a whole multiple of it (cap 144, display 143.86 Hz) follows the display's own rate. The untouched 60
  is never bent to the display.
- **Hitches.** A pause over 100 ms is one step; a slow frame catches up three steps at most (fast forward: eight)
  and lets the rest go; vsyncs are never bunched up after a stall.
- **Replays.** `host_loop` calls `set_fixed_time(replay::active())`: each frame is then exactly one grid period of
  game time and the clock isn't read, so the steps are the same on any host. (Wall-clock pacing of the vsync and the
  flips stays, and changes nothing the guest can see: its clocks are the replay's.)
- **Presentation policy.** `frames_ahead(vsync, low_latency)`: how many presents the game may be ahead of the host's
  replay (render's `kFramesAhead`): 1 with low latency or with vsync off, 2 with plain FIFO vsync. The host's
  present mode is its own (`qilin::host::Picture`: FIFO with vsync, else mailbox, else immediate).

## 6. Player kit and the runtime's command line

- The kit extracts the player's NSPs (base, 1.3.0 update, add-on content) with the player's keys, or points at an
  already-extracted folder, and writes `<game>/layout.txt`:
  ```
  exefs = <dir>
  romfs = <dir>
  aoc.<title id, hex> = <dir>
  ```
- It lifts `main` and `sdk` as in section 1 and builds the program `captaintoad` from the runtime libraries and the
  generated code.
- The program is started with `--game <dir>` and reads `layout.txt` there. Saves, settings and logs go to the data
  folder `qilin/captaintoad` (`host/include/qilin/host/paths.hpp`), or `TOAD_SAVE_DIR` when set, else `QILIN_SAVE_DIR` (the
  player kit launcher's name for the same folder).
- Keys are only ever read from where the player keeps them, at extraction; nothing derived from them is written.

## 7. Ownership

| Path | Owner |
|---|---|
| `CMakeLists.txt`, `runtime/include/nx/`, `runtime/src/` (loader, memory, kernel, HLE registry, services, NVN front end), integration | runtime core |
| `runtime/gpu/` with its own `CMakeLists.txt` and tests | graphics translation |
| `runtime/audio/` with its own `CMakeLists.txt` and tests | audio |
| `runtime/hid/` | input |
| `runtime/game/`, `runtime/font/` | engine |
| `runtime/pacing/` | frame pacing |
| `tools/player-kit/`, `.github/workflows/player-kit*.yml`, arm64 host paths | player kit |

`CMakeLists.txt` adds `runtime/gpu`, `runtime/audio`, `runtime/hid`, `runtime/game` and `runtime/font` with
`add_subdirectory` when they exist; each library's
own file declares its target and its tests (`add_test`). The program links each library as a whole archive, so `NX_HLE` and service registrations in
objects nothing else refers to are kept.
