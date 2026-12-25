# Third-party notices

Libraries the build fetches (pinned, never committed) carry their own licences in their sources. This file holds the notices for third-party work that is copied or adapted into this repository. Copied files keep the copyright header they came with.

| Component | Source and commit | Copyright | Licence | Files |
|---|---|---|---|---|
| AArch64 to C++ recompiler: NSO loader, function bounds from .eh_frame, analysis and jump tables, the instruction emitters | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` | Copyright (c) 2026 vfjoo888 | MIT | `recomp/__init__.py`, `recomp/__main__.py`, `recomp/analysis.py`, `recomp/ehframe.py`, `recomp/emit.py`, `recomp/emit_ext.py`, `recomp/emit_fp.py`, `recomp/emit_int.py`, `recomp/emit_neon.py`, `recomp/emit_neon_wide.py`, `recomp/emit_vldst.py`, `recomp/nso.py`, `recomp/stats.py` |
| Guest CPU context and helpers of recompiled code, the recompiler's module tables | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` | Copyright (c) 2026 vfjoo888 | MIT | `runtime/include/nx/cpu.h`, `runtime/include/nx/module.h`, `runtime/include/nx/runtime.h` |
| Runtime core: guest memory map, Horizon kernel (handles, threads, synchronization, events, memory, svc dispatch), process information, HIPC/CMIF services and the service manager, small system services; the loader's linking, HLE registry and dispatch, and the boot's module initialization | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` | Copyright (c) 2026 vfjoo888 | MIT | `runtime/src/memory.cpp`, `runtime/src/kernel.cpp`, `runtime/src/kernel.h`, `runtime/src/kernel_state.h`, `runtime/src/svc_process.cpp`, `runtime/src/ipc.cpp`, `runtime/src/ipc.h`, `runtime/src/svc_misc.cpp`; parts of `runtime/src/loader.cpp` and `runtime/src/main.cpp` |
| The recompiler and CPU context of the rows above, in their earlier form | https://github.com/vfjoo888/SuperWonders @ `4c30f26817fa4cb175e78297437fe5f01c89995e` | Copyright (c) 2026 BelmanteGu | MIT | the files of the two rows above |
| Fixed 60 Hz logic step under a faster frame rate (its limits: a 100 ms hitch counted as one step, three steps a frame at most, fast forward four times up to eight), controller sampling only on stepping frames, camera interpolation between steps (capture, restore before the next step, a cut at 1000 units or 30 degrees, the look-at matrix rebuilt), graphics prepared again after the cameras move; the shared-font search order and host font list (adapted, rewritten for this game's engine and objects) | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` | Copyright (c) 2026 vfjoo888 | MIT | `runtime/game/include/nx/game/pacing.h`, `runtime/game/include/nx/game/view.h`, `runtime/game/src/overrides.cpp`, `runtime/font/src/shared_font.cpp`, `runtime/font/src/hle_pl.cpp` |
| nn::hid at the API level, adapted (rewritten here): the Npad, touch screen and six-axis state layouts, the history of Npad states, vibration device handles and the motors taking the stronger side, the right-stick pointer, the six-axis orientation from integrated gyro with an accelerometer pull | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` | Copyright (c) 2026 vfjoo888 | MIT | `runtime/hid/src/hle_hid.cpp`, `runtime/hid/src/hle_vibration.cpp`, `runtime/hid/src/motion.cpp`, `runtime/hid/src/state.cpp` |
| The nn::hid row above, in its earlier form | https://github.com/vfjoo888/SuperWonders @ `4c30f26817fa4cb175e78297437fe5f01c89995e` | Copyright (c) 2026 BelmanteGu | MIT | the files of the row above |
| Maxwell block-linear tiling, the ASTC LDR decoder (CPU), the NVN format mapping choices, the shader container and BNTX parsers, the offline shader translator harness and its three translator patches | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/nvn/nvn_tiling.cpp`, `nvn_astc.cpp`, `nvn_format.cpp`; `tools/maxwell/containers.py`, `exefs_shaders.py`, `bntx.py`, `spirv_harness/Program.cs`, `spirv_harness/StaticGpuAccessor.cs`, the translator patches), first published in https://github.com/vfjoo888/SuperWonders (commit `15c49f8826`) | Copyright (c) 2026 vfjoo888; Copyright (c) 2026 BelmanteGu | MIT | `runtime/gpu/src/tiling.cpp`, `runtime/gpu/src/astc.cpp`, `runtime/gpu/src/format.cpp`, `tools/gpu/shader_archives.py`, `tools/gpu/game_textures.py`, `tools/gpu/shader_xlate/Program.cs`, `tools/gpu/shader_xlate/GpuAccessor.cs`, `tools/gpu/shader_xlate/patches/*.patch` |
| ASTC decoding compute shader | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/shaders/astc_decode.comp`), first published in https://github.com/vfjoo888/SuperWonders (commit `a155ae8693`) | Copyright (c) 2026 vfjoo888; Copyright (c) 2026 BelmanteGu | MIT | `runtime/gpu/shaders/astc_decode.comp`, `runtime/gpu/src/astc_decode_spv.inc` (compiled from it) |
| Ryubing shader translator (`Ryujinx.Graphics.Shader`, `Spv.Generator`, `Ryujinx.Common`): fetched and patched at build time, not committed; the patches carry its context lines and the harness calls its API; compiled into the player kits' `bin/shader_xlate` (licence in the kits' `LICENSES/Ryubing shader translator/`) | https://git.ryujinx.app/projects/Ryubing @ `c2c26dee1a1af592e254baecc0bb7322b2f31ca8` | Copyright (c) Ryujinx Team and Contributors | MIT | `tools/gpu/build_shader_cache.py` (fetches it), `tools/gpu/shader_xlate/` |
| .NET runtime, bundled in the player kits' self-contained `bin/shader_xlate` (not committed) | https://github.com/dotnet/runtime, the `Microsoft.NETCore.App.Runtime.<platform>` package `tools/gpu/publish_translator.py` restores | Copyright (c) .NET Foundation and Contributors | MIT (its third-party notices travel with it) | the kits' `LICENSES/Microsoft .NET runtime/LICENSE.txt` and `THIRD-PARTY-NOTICES.txt` |
| bcdec, BC1-BC7 decoder | https://github.com/iOrange/bcdec @ `80859ed3b7afb1c527a2a99d70c61457bea72d0c` (v0.985) | Copyright (c) 2022 Sergii Kudlai | MIT or Unlicense (MIT chosen) | `runtime/gpu/third_party/bcdec/bcdec.h` (opaque black BC1-RGB palette option), `runtime/gpu/third_party/bcdec/LICENSE` |
| NVN format enum values (reconstructed NVN header) | h1k421, as carried in https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` (`runtime/nvn.h`) | Copyright (c) 2020 h1k421 | MIT | `runtime/gpu/src/format.cpp` (the order of its table), `runtime/gpu/include/nx/gpu/format.hpp` |
| Content check of commits: game files, keys, generated code | https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `tools/check_content.py` |
| Emulator save search, adapted (rewritten here): the emulators searched and their per-platform data folders (the yuzu family's `nand/user/save/0000000000000000/<user>/<title>`, Ryujinx's and Ryubing's `bis/user/save/<save>/0` and `/1`), and listing what is found with an emulator and short user id | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/user_profiles.cpp`) | Copyright (c) 2026 vfjoo888 | MIT | `runtime/save/src/import.cpp` |
| The save search above, in its earlier form | https://github.com/vfjoo888/SuperWonders @ `4c30f26817fa4cb175e78297437fe5f01c89995e` (`runtime/src/user_profiles.cpp`) | Copyright (c) 2026 BelmanteGu | MIT | the file of the row above |
| Audio renderer voice lifetime (play state and Stopping, wave buffers taken only while playing, given back on finish, flush and stop, buffers without samples played on arrival, loops and end of stream), the RequestUpdate section order and sizes, aux rings with a 0x40-byte header per side before the samples, sub-mixes folded deepest first, the device sink's 5.1 fold (adapted and rewritten in C++23) | https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` (`runtime/audren.c`, `runtime/audren.h`, `runtime/audio_mixer.c`) | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `runtime/audio/src/renderer.cpp`, `runtime/audio/include/nx/audio/wire.h` |
| The audio renderer of the row above, in its original form | https://github.com/ly05010419/MacNativeGames @ `b75be8cfa704df3701e86130c8ced268e79d6b11` (`games/totk/runtime/audio_renderer.c`, `audio_renderer.h`, `audio_mixer.c`) | Copyright (c) 2026 MacNativeGames contributors | MIT | `runtime/audio/src/renderer.cpp`, `runtime/audio/include/nx/audio/wire.h` |
| Ryujinx.Audio voice state (VoiceInfo, DataSourceHelper) and biquad filter form, the origin of the voice lifetime in the rows above | https://github.com/Ryujinx/Ryujinx, via MacNativeGames @ `b75be8cfa704df3701e86130c8ced268e79d6b11` | Copyright (c) Ryujinx Team and Contributors | MIT | `runtime/audio/src/renderer.cpp`, `runtime/audio/include/nx/audio/dsp.h` |
| The audio frame thread run as a guest thread of the runtime's own (nn::os::CreateThread on an HLE entry point) that signals the renderer's event each 5 ms frame, the output device's name and channel-count answers | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/hle_audio.cpp`) | Copyright (c) 2026 vfjoo888 | MIT | `runtime/audio/hle/hle_audio.cpp`, `runtime/audio/src/client.cpp` |
| NVN replay semantics, adapted (rewritten here on the host's Vulkan device): clears scissored and kept inside the pass on the current targets, copies between textures as an image copy when formats and sizes match and a blit otherwise, rectangles clipped to the level, copies within one image in GENERAL layout with overlapping ones dropped; the 32-bit float stand-ins for D24 depth formats; the NVN enum values the draw state takes (blend factors and equations, compare functions, stencil ops, cull and front face, primitive types, index types) and the sampler mapping (filters, wrap modes, compare, border colour) | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/nvn/nvn_clears.cpp`, `nvn_copy.cpp`, `nvn_format.cpp`, `nvn_enums.cpp`, `nvn_sampler.cpp`) | Copyright (c) 2026 vfjoo888 | MIT | `runtime/render/src/renderer.cpp`, `runtime/render/src/texture_data.cpp`, `runtime/render/src/draw.cpp`, `runtime/render/src/pipeline.cpp`, `runtime/render/include/nx/render/render.hpp` |
| NVN command recording, adapted (rewritten here): the signatures and argument registers of the command buffer's binds (singular, plural and Deferred, these read when recorded), state objects, stencil values per face, polygon offset, depth ranges, draws and compute; state objects decoded while recording through the SDK driver's getters and kept by their raw value; texture views and sampler builders read through the driver's getters; a program's stages as {code GPU address, control section}, 0x18 bytes apart in the Ext form | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/nvn/nvn_state.cpp`, `nvn_binds.cpp`, `nvn_raster.cpp`, `nvn_program.cpp`, `nvn_sampler_objects.cpp`, `nvn_objects.cpp`) | Copyright (c) 2026 vfjoo888 | MIT | `runtime/src/nvn/nvn_draw.cpp`, `runtime/src/nvn/nvn_program.cpp`, `runtime/src/nvn/nvn_objects.cpp` |
| FXAA, the algorithm only (written here from its published description; no code taken): luma edge detection against the neighbourhood's contrast, the edge's direction from second differences, the search for both ends of the edge, the resample across it by the distance to the nearer end, the sub-pixel blend | FXAA 3.11, Timothy Lottes, NVIDIA (2011), as published in `Fxaa3_11.h` | Copyright (c) 2010, 2011 NVIDIA Corporation (the reference source) | none: no code or text of it is copied (its header reserves all rights and grants no licence, so nothing is taken from it) | `runtime/post/shaders/fxaa.frag`, `runtime/post/src/post_spv.inc` (compiled from it) |
| Pipelines built ahead and on worker threads, adapted (rewritten here): a worker pool with a queue for draws waiting before one for building ahead, a draw skipped while its pipeline builds, a VkPipelineCache kept on disk under the device's name and saved off the drawing thread when it grew | https://github.com/vfjoo888/Super3D @ `d692d8579c1818787a72ed1a391db01235bacba6` (`runtime/src/nvn/nvn_pipeline_async.cpp`, `nvn_pipeline_async.h`, `nvn_pipeline_cache.cpp`) | Copyright (c) 2026 vfjoo888 | MIT | `runtime/render/src/pipeline_async.cpp`, `runtime/render/src/pipeline_cache.cpp`, `runtime/render/src/pipeline_store.hpp` |
| Dynamic state delta, adapted (rewritten here): the values of the dynamic states the command buffer holds after a draw, kept until a new command buffer or a pipeline with other dynamic states, and only the changed ones recorded | https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` (`runtime/vk_pipeline.c` vk_pipeline_set_dynamic_delta), after https://github.com/valentderah/totk-pc-recomp @ `752e15bcc7236f1fdefa3b3436a6b80842b29d26` (`runtime/vk_pipeline.c` vk_pipeline_set_dynamic_delta, dyn_vals) | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `runtime/render/src/dynamic_state.hpp`, `runtime/render/src/dynamic_state.cpp`, `runtime/render/src/draw.cpp` (its use) |
| Guest registers in C++ locals, adapted (written here for this lifter's C++ output, and extended to the general registers and NZCV): the per-function rewrite with loads at entry, stores of the changed registers before calls and returns and reloads after calls, an option that trusts the calling convention's callee-saved registers, and the per-function differential test of the plain and the rewritten form | https://github.com/valentderah/totk-pc-recomp @ `eb8c7ea88897e387947a6925fd386d78e461b6a6` and `44bc5887f08780209497e51343a5107ad8cb8a32` (`recomp/vlocals.py`, `recomp/gen.py`, `tests/diff/func.py`), `520e80eb18b4817752fe83ae5ccab748a322eaf1` (`runtime/simd.h`) | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `recomp/locals.py`, `recomp/abi.py`, `tools/bench/`, `tools/tests/lifter_opt_test.py` |
| Single-precision fused multiply-add from one double product and sum, with the correction of halfway and inexact-underflow cases (adapted: the correction falls back to `std::fma`) | musl `src/math/fmaf.c`, https://git.musl-libc.org/cgit/musl, as mirrored at https://github.com/kraj/musl @ `48a619cad667c26e868dbaa5e556c4f0280b86a2` | Copyright © 2005-2020 Rich Felker, et al. | MIT | `runtime/include/nx/cpu.h` (`nx::fma`), `runtime/include/nx/simd.h` (the fused forms in double) |
| FidelityFX Super Resolution 3.1.6 Vulkan compute backend and compiled shaders | AMD FidelityFX SDK v2.4.0, ported through [Wii Sports and Wii Play QilinRecomp](https://github.com/Qilin1066/WiiSports-WiiPlay--QilinRecomp) @ `ba63401411063de6f05a4683b400a2349b8e9b71` | Copyright (c) 2026 Advanced Micro Devices, Inc. | MIT | `host/src/fsr3/`, `tools/fsr3_sdk.py`, `third_party/fsr3/LICENSE.txt` |

Changes made here: the other games' code patches, their helpers and the comments about them are removed; the runtime files take the platform layer, process information and module loading written here, and portable atomics; and the content check lists this game's file types and this project's generated-code marker.

Changes made in `runtime/gpu` and `tools/gpu`: the tiling converts both ways from one walk and handles 3D levels and array layouts; the ASTC decoder works on spans in the caller's thread; the shader container parser reads this game's archives (FSHA, VFXB, raw NVN binaries, headerless compute code); the harness writes a shader pack keyed by SHA-256 and binds every stage; the patches are rebased on the pinned Ryubing commit. Each adapted file says so in its header.

## Licence texts

### Super3D (MIT)

```
MIT License

Copyright (c) 2026 vfjoo888

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### SuperWonders (MIT)

```
MIT License

Copyright (c) 2026 BelmanteGu

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### astral-chain-pc-recomp (MIT)

```
MIT License

Copyright (c) 2026 Valiantsin Dzerakh

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### totk-pc-recomp (MIT)

```
MIT License

Copyright (c) 2026 Valiantsin Dzerakh

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### musl (MIT)

```
Copyright © 2005-2020 Rich Felker, et al.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### MacNativeGames (MIT)

```
MIT License

Copyright (c) 2026 MacNativeGames contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### Ryujinx (MIT)

```
MIT License

Copyright (c) Ryujinx Team and Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### Ryubing (MIT)

```
MIT License

Copyright (c) Ryujinx Team and Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

### bcdec (MIT or Unlicense)

```
This software is available under 2 licenses -- choose whichever you prefer.

------------------------------------------------------------------------------
ALTERNATIVE A - MIT License

Copyright (c) 2022 Sergii Kudlai

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

------------------------------------------------------------------------------
ALTERNATIVE B - The Unlicense

This is free and unencumbered software released into the public domain.

Anyone is free to copy, modify, publish, use, compile, sell, or
distribute this software, either in source code form or as a compiled
binary, for any purpose, commercial or non-commercial, and by any
means.

In jurisdictions that recognize copyright laws, the author or authors
of this software dedicate any and all copyright interest in the
software to the public domain. We make this dedication for the benefit
of the public at large and to the detriment of our heirs and
successors. We intend this dedication to be an overt act of
relinquishment in perpetuity of all present and future rights to this
software under copyright law.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.

For more information, please refer to <https://unlicense.org>
```

### h1k421 NVN header (MIT)

```
MIT License

Copyright (c) 2020 h1k421

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```
