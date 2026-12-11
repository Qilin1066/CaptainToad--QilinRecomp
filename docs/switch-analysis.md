# What Captain Toad: Treasure Tracker is made of

Measured on 2026-12-11 from the USA release: base game `01009BF0072D4000` v0 and its update `01009BF0072D4800` v196608 (display version 1.3.0), with `tools/switch/nsp.py` and `tools/switch/nso_info.py`. No game data is reproduced here, only sizes, counts and names of public SDK interfaces.

## Containers

| Title | Content | Size | Notes |
|---|---|---|---|
| Base v0 | Program NCA | 1,585 MB | ExeFS 11 MB (`main`, `sdk`, `rtld`, `main.npdm`), RomFS 1,574 MB, logo section |
| Update v196608 | Program NCA | 171 MB | ExeFS 13.6 MB (complete), RomFS as a BKTR patch over the base's |
| Special Episode (`…5002`) | PublicData NCA | 0.1 MB | add-on content RomFS |
| Shifty Shrine (`…5001`) v65536 | PublicData NCA | 266 MB | add-on content RomFS |

Every program NCA uses a rights ID (title-key crypto); the base uses key generation 4, the update and both add-ons generation 7. The patched RomFS has 2,069 files, 1,569 MB: `ObjectData/` 1,512 files, `StageData/` 214, `LayoutData/` 176, `SoundData/` 74, `LocalizedData/` 39, `ShaderData/` 31, `SystemData/`, `EffectData/`, `FontData/`, `common/`.

## The two `main`s

| | v0 (base) | 1.3.0 (update) |
|---|---|---|
| Architecture | AArch32 (`NX32`) | **AArch64 (`NX64`)** |
| Build | `Kinopio-S` | `PaperBag` |
| SDK libraries | gfx 4.4.1, NintendoWare 4.4.0 | gfx 8.2.0, NintendoWare 8.2.0 (Font 5.4.0) |
| Dynamic symbols | none readable | **49,260** (48,804 defined, 41,541 functions; 455 imported) |

The port is built from 1.3.0: it is 64-bit, it carries the add-on content support, and its full symbol table names every function of the game.

## Modules (1.3.0)

| Module | .text | .rodata | .data | .bss | Functions found | Notes |
|---|---|---|---|---|---|---|
| `main` | 7.08 MB | 9.07 MB | 1.08 MB | 1.43 MB | 42,855 | the game, its engine and NintendoWare |
| `sdk` | 5.51 MB | 6.92 MB | 0.40 MB | 0.78 MB | 34,981 | nnSdk 8.2.0, NVN 8.2.0, libz |
| `rtld` | 6.7 KB | | | | | the dynamic linker: not needed (the host links) |

There are no `subsdk` modules. `main` has 77,280 RELATIVE, 2,566 ABS64, 424 JUMP_SLOT and 28 GLOB_DAT relocations.

## Instructions (1.3.0 `main`)

1,769,991 instructions, 165 distinct mnemonics (292 instruction forms across `main` and `sdk`, every one of which the lifter handles: `tools/tests/switch_formats_test.py`).

| Class | Count | Share |
|---|---|---|
| integer | 640,535 | 36.2% |
| loads and stores | 539,910 | 30.5% |
| branches | 339,198 | 19.2% |
| scalar FP | 84,818 | 4.8% |
| FP loads and stores | 57,681 | 3.3% |
| NEON | 35,909 | 2.0% |
| acquire/release | 2,889 | 0.16% |
| exclusive (LDXR/STXR family) | 1,644 | 0.09% |
| barriers | 13 | |

`main` has **no SVC and no system-register access at all** (no `mrs`/`msr`, no `tpidrro_el0`): every operating-system interaction goes through its 455 imports. 67,388 `udf #0` words are padding between functions. `sdk` holds the SVCs (61 distinct numbers) and the TLS and counter reads (`tpidrro_el0` 56, `cntpct_el0` 32).

## What `main` imports (455 symbols)

| Group | Count | What |
|---|---|---|
| `nn::audio` | 80 | the audio renderer API (NintendoWare Atk) |
| `nn::hid` | 65 | Npad, touch screen, six-axis |
| `nn::os` | 62 | threads, mutexes, events, light events, message queues, TLS slots, ticks, memory heap |
| `nn::util` | 35 | binary file headers and relocation tables, UTF conversions, printf, math tables |
| `nn::fs` | 24 | `MountRom`, `MountSaveData`, `MountAddOnContent`, files and directories |
| `nn::fontll` | 24 | the scalable font engine |
| `nn::oe` | 15 | operation mode, performance mode, focus, notifications, language |
| `nn::nfp` | 14 | amiibo |
| `nn::diag` | 11 | logging, aborts, backtraces |
| `nn::mem`, `nn::lmem` | 12 | standard allocator, frame heap |
| `nn::prepo`, `nn::account`, `nn::time`, `nn::vi`, `nn::pl`, `nn::aoc`, `nn::ec`, `nn::err`, `nn::settings`, `nn::pctl` | 44 | play reports, user, clock, display layer and vsync, shared font, add-on content, shop, error applet, language, stereo vision |
| `nv::`, `nvnBootstrapLoader` | 4 | graphics init; NVN's procedures come through the loader (524 `nvn*` names in `main`) |
| `glslc*` | 8 | the GLSL compiler interface |
| C library | ~60 | `mem*`, `str*`, `printf` family, `sin`/`cos`/`pow`…, `rand`, `time` |
| C++ ABI | 6 | guards, `__cxa_pure_virtual`, RTTI vtables, `std::string::assign` |

This import list is the boundary the runtime stands at: what `main` asks the SDK for can be answered by host code, by name, instead of by Horizon's IPC services below the SDK.

## Shaders

`ShaderData/*.szs` (Yaz0 SARC archives of NintendoWare shader archives, 31 files, the largest `RenderMaterial.szs` at 1.6 MB), `SystemData/LayoutShader.szs`, and NVN shader binaries in `common/shaders` and `SystemData`: compiled Maxwell (GM20B) code, to be translated to SPIR-V.

## Lifting

`python -m recomp` (2026-12-11): `main` 42,860 functions, 1,702,611 instructions, 296 jump tables, 141 files, 161 MB of C++ in 53 s; `sdk` 34,990 functions, 1,337,839 instructions, 540 jump tables, 110 files, 121 MB in 40 s. **0 unhandled instructions** in either. (An earlier C-emitting lifter gave the same function and jump-table counts for `main`, and its C compiled with Clang without an error.)
