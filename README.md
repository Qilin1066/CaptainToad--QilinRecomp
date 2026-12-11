# Captain Toad: Treasure Tracker — QilinRecomp

A native PC port of *Captain Toad: Treasure Tracker* for Nintendo Switch, by static recompilation: the game's AArch64 code is lifted to C++ ahead of time and built for the host, the Switch's operating system services are provided by the runtime, and its NVN graphics run on Vulkan 1.3. It is one of the Qilin family of recomps and shares their front end: the window, Vulkan presentation, controllers, sound output, data folders, the player kit and the release tooling.

**Status: early.** The game's code lifts completely; the runtime that boots it is being built. The game does not run yet. See [`docs/switch-analysis.md`](docs/switch-analysis.md) for what the game is made of and [`CHANGELOG.md`](CHANGELOG.md) for what each version adds.

## Game files

Nothing from the game is in this repository, and nothing built from it may be shared. You need:

- your own dump of the game, version **1.3.0** (the base game and its 1.3.0 update, as NSP files). The base game's own code is the 32-bit build; 1.3.0 is the 64-bit one this port is built from;
- optionally the *Special Episode* add-on content;
- the keys of **your own** console (`prod.keys`, and `title.keys` for eShop titles), which the extraction tool reads from where you keep them. It never copies them, and nothing it writes contains them.

Extract once, outside the repository:

```sh
python tools/switch/nsp.py --keys <your prod.keys> --title-keys <your title.keys> exefs "<base>.nsp" game/v0/exefs
python tools/switch/nsp.py --keys ... --title-keys ... exefs "<1.3.0 update>.nsp" game/v196608/exefs
python tools/switch/nsp.py --keys ... --title-keys ... romfs "<1.3.0 update>.nsp" game/v196608/romfs --base "<base>.nsp"
```

The update's RomFS is a patch over the base game's, so its extraction reads both. The tool needs `pycryptodome` (and `lz4` for speed).

## Building

| Compiler | Minimum |
|---|---|
| GCC | 14 |
| Clang | 19 |
| Xcode (AppleClang) | 16 |
| MSVC | Visual Studio 2022 17.10 (the front end and its tests only) |

CMake fetches SDL3, the Vulkan headers, volk and Dear ImGui at pinned versions. The runtime core and what the lifted code calls (`runtime/include/nx/cpu.h`) use GNU extensions: they need GCC or Clang (on Windows, MinGW's Clang, as the downloads use). MSVC's own compiler builds the rest.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

That builds the front end and the tests, which need no game files. Lifting the game's code to C++ (Python 3.12 with `capstone` and `lz4`):

```sh
python -m recomp game/v196608/exefs/main generated/v196608/main --name main --base 0x4000000000 \
    --dispatched runtime/game/data/v130_dispatched.txt
python -m recomp game/v196608/exefs/sdk  generated/v196608/sdk  --name sdk  --base 0x4010000000
```

The generated C++ is the game's code in another form: it stays on your machine, outside the repository.

## Layout

| Folder | What |
|---|---|
| `recomp/` | The AArch64 lifter: NSO loading, function discovery, jump tables, C++ emission |
| `runtime/` | What lifted code runs on: the guest CPU state and its helpers (`include/nx`), and the family's shared runtime pieces (`include/qilin`, `src`); [docs/runtime-interfaces.md](docs/runtime-interfaces.md) |
| `host/` | The family's host layer: window, Vulkan, controllers, audio, data folders, picture post-processing |
| `tools/switch/` | Reading your NSP dumps (PFS0, NCA, BKTR updates, RomFS) and inspecting NSO modules |
| `tools/tests/` | Checks that need no game files |
| `docs/` | Analysis and design notes |

## Versions and changes

Releases are tagged `vX.Y.Z`; every release is recorded in [`CHANGELOG.md`](CHANGELOG.md). The version lives in `project(... VERSION ...)` in `CMakeLists.txt`.

## Licence

All rights reserved. No license is granted for this project's own code or documentation. Third-party code copied or adapted into this repository keeps its own licence and copyright header; [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md) lists each piece with its source, licence and files. The dependencies CMake fetches keep theirs: SDL3 (zlib), the Vulkan headers (Apache-2.0 or MIT), volk (MIT), Dear ImGui (MIT), SMAA (MIT) and AMD FidelityFX FSR 1 (MIT).

Captain Toad: Treasure Tracker, its code and data, belong to Nintendo and are not covered by anything here: you need your own copy.

This is an unofficial fan project, not affiliated with or endorsed by Nintendo. Nintendo, Nintendo Switch and Captain Toad are trademarks of Nintendo; they are used here only to name the game this project works with. The repository carries no Nintendo artwork, logos, code, data or keys.
