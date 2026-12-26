# runtime/gpu: shaders, textures and formats for the NVN layer

`toad_gpu` is the part of the graphics port that needs no GPU: it turns the game's Maxwell shader programs into
SPIR-V, block-linear texture data into linear rows, ASTC and BCn blocks into texels, and NVN formats into Vulkan
formats. Pure functions over host pointers and sizes: no Vulkan device, no window, no threads, no `nx::CPU`
(`docs/runtime-interfaces.md`, section 4). The NVN layer owns the device and calls in here.

```cmake
add_subdirectory(runtime/gpu)                  # the top level does this
target_link_libraries(<nvn layer> PRIVATE toad_gpu)
```

Headers are under `include/nx/gpu/`, namespace `nx::gpu`.

## Shaders: translated ahead of time, at install

The game's programs are Maxwell (GM20B) machine code. `tools/gpu/build_shader_cache.py` turns all of them into
SPIR-V once, on the player's computer, with the Ryubing shader translator (MIT). The output is one file,
`<game folder>/shaders.pack` (next to `layout.txt`), which the runtime opens at start.

**Why at install, not at build time or at run time:**

- *Not at build time.* The shaders are game data: they come from the player's own dump, so they cannot be in the
  repository or in a release. The player kit already extracts the game, so it translates right after.
- *Not at run time.* Translating ahead of time means the runtime carries no translator and no hitch at a
  program's first draw. It costs nothing in coverage, because the game builds no shaders at run time: every
  program is in a RomFS archive or in `main` (the census below finds them all).
- *What a miss means.* A program the step did not see comes back as `ShaderError::not_in_pack`, and its key
  names it. That is a bug in the census and should be reported, not translated on the spot.

### In the player kit: no .NET on the player's computer

The translator is C#, but players never install .NET:

- The kit carries it as one self-contained, trimmed executable per platform: `kit/bin/shader_xlate.exe` on
  Windows, `kit/bin/shader_xlate` on Linux, and `kit/bin/shader_xlate-arm64` / `-x86_64` on macOS. Each is about
  11 MiB.
- `tools/gpu/publish_translator.py` builds them, from the pinned Ryubing source with the patches. The kit
  workflows run it before packaging, with the .NET 10 SDK from `actions/setup-dotnet`.
- `tools/player-kit/kit-shaders.sh` puts them in the kit, with the scripts below and the licences.
- The trimmed executable writes a pack byte-identical to the SDK build's (checked over the whole game).

The kit's step 3, `qilin shaders {work}/game --kit {kit}`, runs this on the kit's Python:

```
build_shader_cache.py --translator <kit translator> --romfs <romfs> --exefs <exefs>
    --work <game>/shader-work --out <game>/shaders.pack --threads <half the cores, 1..4> --clean
```

- It takes about 2 minutes on this 4-core PC (2 threads), and the pack is 164 MiB.
- On Android `--part 500` is added: the translator is started for 500 programs at a time, and `shaders.pack.begun`
  keeps what is translated, so that a build that was cut off goes on from there. The pack is the same to the byte.
  Elsewhere each start of the translator costs more than that is worth.
- It is skipped when `shaders.pack.stamp` shows the pack was already made from the same files with the same
  translator. A rebuild therefore costs a fraction of a second.

### From source (development)

```
python tools/gpu/build_shader_cache.py --romfs <romfs> --exefs <exefs> --work <dir outside the repo>
    [--threads 2] [--translator <exe> | --dotnet <dotnet> [--ryubing <source dir>]]
    [--spirv-val <spirv-val>] [--all-romfs] [--clean]
```

What it does, in order:

1. Fetches Ryubing at the pinned commit and checks its SHA-256 (or uses `--ryubing`).
2. Copies the three projects it needs and applies the patches in `tools/gpu/shader_xlate/patches/`.
3. Builds `tools/gpu/shader_xlate` with `dotnet build`.
   - Steps 1–3 are skipped when `--translator` names a published executable.
4. Runs `tools/gpu/shader_archives.py extract` to collect every distinct code block with its control section.
   - It reads only the RomFS shader folders: `ShaderData`, `SystemData`, `EffectData`, `LayoutData` and `common`.
   - `--all-romfs` reads every file instead. That takes minutes longer and finds the same programs.
5. Translates every block, with two threads by default. A program the translator throws on is retried once in its
   debug mode, which avoids a call-argument bug. A `--spirv-val` that fails drops the program.
6. Writes `shaders.pack`, plus `results.tsv` and `summary.txt` (one line per program, and the counts).

`tools/gpu/shader_archives.py census <romfs> --exefs <exefs>` prints the counts without translating anything.

### Census (v1.3.0, RomFS + ExeFS)

| Source | Files | Stages | Distinct programs |
|---|---|---|---|
| `ShaderData` (BNSH in FSHA/SARC) | 31 | 11811 | 2636 |
| `SystemData` (agl, BAHS, raw NVN) | 3 | 6950 | 2625 |
| `EffectData` (VFXB `.ptcl`) | 2 | 5660 | 1911 |
| `LayoutData`, `common` | 6 | 28 | 11 |
| ExeFS `main` (built in, found by a sweep) | 1 | 40 | 40 |
| **Total** | | **24489** | **7223** (5010 pixel, 2189 vertex, 23 compute, 1 geometry) |

`ObjectData` and `StageData` hold no programs. The Gfx2 `.gsh` files and the big-endian `LayoutShader.szs` are Wii
U leftovers. In this SDK (8.2) compute code blocks have no 0x30-byte header and start at 0.

Translation (Ryubing `c2c26dee`, the three patches, spirv-val from SPIRV-Tools vulkan-sdk-1.4.363.0):

- **All 7223 programs translate and pass `spirv-val --target-env vulkan1.2`.** That covers all 24489 stages.
- 7184 programs translate on the first attempt. The other 39 (20 of the 23 compute programs, 14 pixel, 5 vertex)
  need the debug-mode retry, because of `GenerateCall` argument bugs in the translator.
- Translating takes 119 s on 2 threads. Finding the programs in the shader folders and ExeFS takes 19 s before that.
- The pack is 164 MiB.
- Draw-time questions the programs ask: graphics state (7200 programs), normalized coordinates (6181), draw
  parameters (2189), sampler type (9), unaligned storage (6). The answers are in the table below.

### Looking a program up

```cpp
auto pack = nx::gpu::ShaderPack::open(path);                 // std::expected<ShaderPack, std::string>
auto r = nx::gpu::translate_shader(*pack, control, code);    // std::expected<const ShaderInfo*, ShaderError>
```

`control` is the NVN control section, which is host memory. `code` is the program's code block: the caller turns
its GPU address into a host pointer. The block's size is control +0x704. The key is the first 16 bytes of the
SHA-256 of the code block. `shader_key()` and `ShaderPack::find()` are the same lookup, split in two.

A record is read from the pack on first use and kept until the pack is destroyed. `find` can be called from several
threads at once. `ShaderInfo` holds:

- the stage, the SPIR-V, and the compute work group and shared memory size;
- the bindings, each with where Maxwell gets it from:
  - uniform buffers: constant bank `c[slot]`;
  - storage buffers: the bank and offset holding the buffer's address (a word offset in the pack, bytes in
    `StorageBuffer`);
  - textures and images: the bank and word holding the handle, the sampler type, and the image format;
- the vertex input and fragment output locations and their numeric types;
- `c[1]` (the program's constant data, inside its code block);
- the `kUses*` flags.

### Binding the translated SPIR-V

It follows the translator's Vulkan layout:

- **Descriptor sets:** 0 uniform buffers, 1 storage buffers, 2 textures, 3 images.
- **Binding ranges per stage:** 18 uniform, 16 storage, 128 texture and 32 image bindings. The upper half of the
  texture and image ranges is for buffer textures.
- **Which range a stage uses:** `binding_slot()`. Vertex and compute use slot 0, fragment 1, geometry 2,
  tessellation control 3, tessellation evaluation 4.

What the NVN layer binds:

- **Set 0, binding 0** is the translator's support buffer, 0x570 bytes. It is one binding, shared by every stage,
  not one per stage range: a stage's constant banks start at binding `18 * binding_slot(stage) + 1`, so the
  first binding of every other stage range (18, 36, ...) is never used. Each `UniformBuffer` gives its exact
  binding.
  - Start from `support_buffer_defaults()`: render scale 1, alpha test off.
  - Write `viewport_inverse` (0x90) and `viewport_size` (0xa0) per draw, and the alpha test word (0x00,
    `kSupportAlphaTest`; see alpha test below).
- **`c[1]`** is `constant_size` bytes at `constant_offset` in the code block.
- **`c[3 + n]`** is the game's uniform buffer binding n.
- **`c[0]`** is the driver constant bank. The layer fills it with the storage buffer addresses at the offsets in
  `StorageBuffer`, and with the bound sampler handles of `c[2]` (word `8 + 2n` is sampler binding n).

### Draw-time state fixed at translation

The translator asks about draw-time state. Ahead of time, each question gets one fixed answer, listed below. Each
`results.tsv` line says which of these the program asked about. If the game breaks one of them, the fix is a
variant: a second record under a derived key. No program has needed one yet.

| Question | Answer |
|---|---|
| Topology | triangles |
| Alpha test | off (the pass below adds it, driven by the support buffer) |
| Vertex attribute and render target types | float |
| Viewport | origin upper left, depth 0..1 (see depth mode below), no y negate |
| Point size | 1 |
| Texture type for a handle | 2D, normalized coordinates (sampled textures declare their own type) |
| Image format | RGBA8 when the shader declares none |
| Texture pool size | 4096 |
| Draw parameters in a constant buffer | no |

**Depth mode.** NVN's default depth mode is NEAR_IS_MINUS_W (clip z from -w to w), but the SPIR-V is for Vulkan's
0..w. Where the device has `VK_EXT_depth_clip_control`, set `negativeOneToOne` and nothing else is needed.
Otherwise, use the specialization constant `kDepthRemapSpecId`:

- Every vertex, tessellation evaluation and geometry program that writes `gl_Position` has it (`kHasDepthRemap` in
  its flags). It is a boolean and defaults to false.
- Set it to true in the last stage before the rasterizer only. That stage then ends with `z = (z + w) / 2`, at
  each return and before each `EmitVertex`, where the translator itself would put it.
- `tools/gpu/shader_xlate/DepthRemap.cs` adds it to the translated module, so the pack keeps one SPIR-V per
  program.

**Alpha test.** NVN's alpha test (the colour state's `NVNalphaFunc` with `nvnCommandBufferSetAlphaRef`) has no
Vulkan counterpart, so the fragment program discards for it:

- Every fragment program with a float vec4 colour target 0 has it (`kHasAlphaTest` in its flags). Before each
  return, after its outputs, it discards the fragment unless `out0.a <func> reference` passes.
- The function and reference are dynamic: the u32 at `kSupportAlphaTest` (0x00) of the support buffer, from
  `alpha_test_word(func, reference)`. Zero, the default, is no test. Write it per draw from the bound colour state
  and the command buffer's alpha reference; the pipeline does not depend on it. The reference loses its low 3
  mantissa bits to the function's.
- A NaN alpha or reference passes only `ALWAYS` and `NOTEQUAL`.
- `tools/gpu/shader_xlate/AlphaTest.cs` adds it to the translated module. `tests/alpha_test.cpp` draws with it on a
  Vulkan device, one alpha test word per row (its shaders come from `tools/gpu/gen_alpha_test_spv.py`).

The host is answered as a Vulkan 1.2 desktop GPU: geometry shaders, non-uniform indexing, subgroups of 32, no
float64 and no transform feedback. The one geometry program (`RenderFinFur`, fin fur) needs geometry shaders, which
MoltenVK lacks: on macOS the layer must skip that pass or emulate it.

## Textures

```cpp
nx::gpu::TextureLayout l = nx::gpu::describe_texture(desc);  // levels, layers, offsets, sizes
nx::gpu::deswizzle_texture(l, tiled, linear);                 // every level and layer
nx::gpu::deswizzle(src, dst, surface);                        // one surface; swizzle() is the reverse
```

`Surface` and `TextureDesc` take the block height and depth as log2 GOBs, the form NVN's texture builder and BNTX
use. Each mip level's block size shrinks with the level, as the hardware does it. Array layers are one level-0
block apart.

In the linear copy, the levels are packed one after another, and each level holds all its layers. Each level starts
at a multiple of 16 bytes and of the element size, which is what `vkCmdCopyBufferToImage` needs for its offsets.

### Compressed formats

| Function | Input | Output |
|---|---|---|
| `decode_astc()` | ASTC LDR blocks | RGBA8 (UNORM or sRGB) |
| `decode_bc()` | BC1–BC7 blocks | RGBA8, or RGBA16F for BC6H |

`decode_astc()` returns the number of bad blocks; each one decodes to magenta. `decode_bc()` uses bcdec (MIT).

`astc_decode_spirv()` is the same ASTC decoder as a compute shader, for the upload path on hosts without ASTC.
`astc_gpu.hpp` gives its bindings and push constants. The shader source is `shaders/astc_decode.comp`. After editing
it, rerun `tools/gpu/gen_spirv.py`, which writes `src/astc_decode_spv.inc`; that file is committed, so the build
needs no shader compiler.

## Formats

```cpp
nx::gpu::FormatInfo f = nx::gpu::vk_format(nvn_format, caps);
```

It covers every `NVNformat` value, 0x01 to 0x9c. Each result gives:

- the VkFormat number;
- the size of the data the game supplies: texels per element and bytes per element;
- the aspect, and whether the format is sRGB or vertex-only;
- the component swizzle (RGBX formats read alpha as one);
- whether the data must be decoded first.

`HostCaps` says what the host lacks. When it lacks something, the result is a format the host can use instead:

| Missing on the host | Becomes |
|---|---|
| ASTC | RGBA8 (UNORM or sRGB), `decode = astc` |
| BC | RGBA8, with BC6H to RGBA16F |
| D24 formats | their 32-bit float relatives |
| A4B4G4R4 | R4G4B4A4 with a swizzle |

The vertex formats `*_UI2F` and `*_I2F` map to Vulkan's SCALED formats. Vulkan has no 32-bit SCALED format, so
those map to UINT and SINT.

## Tests

`ctest` runs on synthetic data and needs nothing from the game:

| Test | What it checks |
|---|---|
| `tiling` | Every byte against the GOB address formula: odd sizes, block heights 1–32, 3D, both directions, mip and layer layouts |
| `astc` | Hand-encoded void-extent and direct blocks against the specification's arithmetic; reserved encodings; clipped images |
| `bc` | Hand-built BC1–BC7 blocks |
| `format` | All 156 NVN values, the substitutions, and the Vulkan numbers against `vulkan_core.h` when `TOAD_GPU_VULKAN_INCLUDE` or `Vulkan::Headers` is available |
| `shader_pack` | SHA-256 against the FIPS 180-4 examples; packs built in the test; lookups through a control section; damaged packs |

`toad_gpu_game_check` is local only. It runs over the real game when these are set, and skips itself (exit 77)
otherwise:

- `TOAD_SHADER_WORK`: `build_shader_cache.py`'s `--work` folder, from a run without `--clean` (which keeps the
  extracted programs, in `jobs-<fingerprint>/`), and `TOAD_SHADER_PACK=<game folder>/shaders.pack` when `--out` put
  the pack outside it. Every extracted program is looked up exactly as the NVN layer would look it up.
- `TOAD_TEXTURES`: the output of `tools/gpu/game_textures.py <romfs> <dir>`. Every block-linear texture's layout is
  checked against the mip offsets in its file. The textures with data are deswizzled, and the compressed ones are
  decoded.

Last run (v1.3.0), all passing:

- **Shaders:** all 7223 programs (24489 stages) found in the pack with the right stage; the lookups take 2.3 s in
  all.
- **Textures:** 11087 textures, all block linear.
  - Every layout matches its file's mip offsets and size.
  - 5493 distinct ones (825 MiB) were deswizzled, and 5251 compressed ones decoded with no bad ASTC block.
  - The game mostly uses BC1, BC3, BC4, BC5 and BC7, plus a few ASTC 4x4 sRGB textures and some RGBA8.

Build the library on its own:

```
cmake -S runtime/gpu -B build-gpu
cmake --build build-gpu -j2
ctest --test-dir build-gpu
```
