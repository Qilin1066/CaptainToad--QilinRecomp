# Third-party notices

Libraries the build fetches (pinned, never committed) carry their own licences in their sources. This file holds the notices for third-party work that is copied or adapted into this repository. Copied files keep the copyright header they came with.

| Component | Source and commit | Copyright | Licence | Files |
|---|---|---|---|---|
| AArch64 lifter and code generator: NSO loader, function discovery, jump tables, register analysis, C emission, code patch table, guest address layout | https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `recomp/gen.py`, `recomp/lifter.py`, `recomp/simd_c.py`, `recomp/nso.py`, `recomp/module.py`, `recomp/flags.py`, `recomp/regs.py`, `recomp/ipa.py`, `recomp/jumptables.py`, `recomp/patches.py`, `recomp/layout.py`, `recomp/vlocals.py`, `tools/hostmem.py`, `tools/check_content.py` |
| Guest CPU state and the FP/SIMD helpers lifted code compiles against | https://github.com/captainj-sparrow/astral-chain-pc-recomp @ `3ed463db9feab4695c5b4cd99a5cffced3282d4b` | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `runtime/cpu.h`, `runtime/simd.h`, `runtime/simd_fp.h`, `runtime/fma.c` |
| Lifter, code generator, FP/SIMD lowering, NSO loader and CPU headers (the origin of the rows above) | https://github.com/peiikai/LASRecomp @ `da35b83a9611d046a9a681aae668d7085954d37f` | Copyright (c) 2026 Peiikai | MIT | `recomp/lifter.py`, `recomp/simd_c.py`, `recomp/nso.py`, `recomp/gen.py`, `recomp/module.py`, `runtime/cpu.h`, `runtime/simd.h`, `runtime/simd_fp.h` |
| V registers in C locals, cheaper FPCR checks in the FP helpers (the origin of those parts of the rows above) | https://github.com/valentderah/totk-pc-recomp @ `44bc5887f08780209497e51343a5107ad8cb8a32`, `922edb177d9dc0ba73e3ddf19af03e7567bf48ba`, `520e80eb18b4817752fe83ae5ccab748a322eaf1` | Copyright (c) 2026 Valiantsin Dzerakh | MIT | `recomp/vlocals.py`, `recomp/gen.py`, `runtime/cpu.h`, `runtime/simd.h`, `runtime/simd_fp.h` |

Changes made here: the guest layout and version tags are Captain Toad: Treasure Tracker's, the other game's code patch helpers and comments about it are removed, and the generated-code marker is this project's.

## Licence texts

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

### LASRecomp (MIT)

```
MIT License

Copyright (c) 2026 Peiikai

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

This license covers LAS Recomp's own code. It does not cover The Legend of Zelda: Link's Awakening or any other
Nintendo property, nor the third-party components in third_party/, which keep their own licenses.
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
