# Engine map: Captain Toad: Treasure Tracker 1.3.0

What the game's engine is, measured from the 1.3.0 `main` (AArch64, build "PaperBag", SDK 8.2.0), and where the
runtime takes hold of it for frame pacing, high frame rates, resolution, aspect ratio, depth of field, the HUD, the
mouse camera and the system fonts. The hook table at the end is `runtime/game/src/sites_v130.cpp`; the code that uses
it is `runtime/game/` and `runtime/font/`.

Everything here was read from `main`'s own symbol table (49,260 dynamic symbols, 41,541 of them functions) and its
code (disassembled from the extracted image, and the lifted C++). Addresses are `main`-relative.

## 1. The engine

EPD Tokyo's engine, in the same generation as the studio's other Switch games: `sead` (the base library), `agl`
(graphics), `al` (the game framework: actors, scenes, cameras, layouts), NintendoWare (`nn::g3d` models, `nn::ui2d`
layouts, `nn::font`, `nn::vfx`), and `eui` (the engine's UI kit). The game's own code is in the global namespace and
`kp::` (Kinopio).

| Namespace | Function symbols |
|---|---|
| `al::` | 10,483 |
| `sead::` | 3,566 |
| `agl::` | 3,506 |
| `kp::` | 1,804 |
| `eui::` | 1,150 |
| `nn::ui2d::` | 888 |
| `nn::font::` | 477 |
| `nn::g3d::` | 356 |

(Counted over every function symbol, aliases included: a constructor's C1 and C2 names count twice.)

The family's frame structure is all here under the usual names, so the mechanisms other games of the engine use
carry over by symbol:

- **The frame**: `sead::GameFrameworkNx::mainLoop_` calls `procFrame_` through the vtable for ever. The game's
  framework is `al::GameFrameworkNx` (`procFrame_` 0x40cc50, `procDraw_` 0x40cdb0, `present_`, `waitForGpuDone_`).
  `procFrame_` runs the task manager's calc, `startCommandList`, then the draw and present through the vtable.
- **The logic step**: `RootTask::calc` creates `GameSystem` and calls `GameSystem::movement` (0x26abc0) through its
  vtable once per frame. `movement` is `al::GamePadSystem::update`, the nerve (whose `exePlay` updates the sequence:
  `ProductSequence::update` -> `al::Sequence::update` -> the scene), `al::AudioSystem::update`, then
  `GameDataFunction::addToTotalPlayTime(1)`. Play time counts frames: one logic step is one sixtieth of a second.
- **Controllers**: `sead::ControllerMgr::calc` (0x56a3b0) runs as a task in the calc phase, through vtables only.
- **60 Hz**: `Application::init` builds `sead::GameFrameworkNx::CreateArg` with a vsync wait interval of 1 (the first
  field, copied to framework+0xa0 and read by `setVBlankWaitInterval` and `waitVsyncEvent_`): the game runs at 60
  frames a second, one logic step each.
- **Scenes**: `al::Scene` keeps its `al::LiveActorKit` at +0x90 (`Scene::getCameraDirector` reads +0x90, then the
  kit's +0x28); the current scene of `ProductSequence` is at +0x78 and its "alive" byte at scene+0x80. The kit's
  `clearGraphicsRequest`, `updateGraphics` and `preDrawGraphics` are the per-frame graphics bookkeeping; the scenes'
  `control()` (StageScene, SimpleScene, DemoScene, EndingScene) call `preDrawGraphics`.
- **Cameras**: `al::CameraDirector::update` runs each view's `al::CameraPoseUpdater::update`. The updater keeps a
  `sead::LookAtCamera` at +0x28 (the poser fills it through `makeLookAtCamera`; matrix +0x08, pos +0x38, at +0x44,
  up +0x50) and a `sead::PerspectiveProjection` at +0x88, which it sets every step with
  `PerspectiveProjection::set(near, far, fovy, aspect)` from its own +0x148, +0x14c, +0x154 (degrees, times pi/180)
  and +0x150. The projection keeps near +0x98, far +0x9c, fovy +0xa0, its sine, cosine and tangent of half fovy at
  +0xa4..+0xac, aspect +0xb0 and a dirty byte at +0x8.
- **Models**: an actor's `al::ModelKeeper` holds an `alModelCafe` (the engine's model wrapper from its Wii U days;
  there is no `al::ModelCtrl` in this game). `alModelCafe::calc` plays the skeletal animation
  (`al::AnimPlayerSkl::calcSklAnim`), then `al::SimpleModelG3D::updateWorldMatrix` and `updateGPUBuffer`; the
  `nn::g3d::SkeletonObj` is at `[[cafe+0x18]+0x8]+0x38`, bone count at +0x50. Nine model drawers
  (`al::ModelDrawer{CubeMap, Deferred, DeferredFootPrint, DeferredSilhouette, DeferredSky, DepthOnly, DepthShadow,
  Forward, Invincible}::draw`) walk the keepers (+0x24 count, +0x28 items).
- **Graphics setup**: `Application::init` calls `sead::GameFrameworkNx::initializeGraphicsSystem(heap, {1920, 1080})`
  and `al::GameFrameworkNx::initAgl(heap, 1920, 1080, 1920, 1080, 1280, 720)`: a 1920x1080 virtual screen, a
  1920x1080 frame buffer docked and 1280x720 handheld (RGBA8, `agl::TextureFormat` 0x22).
- **Layouts**: NintendoWare `nn::ui2d` layouts drawn by `al::LayoutKit` on `agl::lyr` layers, against the 1920x1080
  virtual screen; each layer sets its own projection in `agl::lyr::Layer::calc_`.
- **Depth of field**: `al::DepthOfFieldDrawer` (update, draw) over `agl::pfx::DepthOfField` (draw, drawCompose_,
  vignetting, mip maps of colour and depth).

Where it differs from the family's later games, as found:

| | This game | |
|---|---|---|
| Model wrapper | `alModelCafe` under `al::ModelKeeper` | no `al::ModelCtrl`; skeletons reached through `al::SimpleModelG3D` |
| Model drawers | 9 kinds | the interpolation hooks per drawer are 9, not more |
| Camera step | `al::CameraDirector::update` -> `CameraPoseUpdater::update` -> `sead::PerspectiveProjection::set` | the projection is `sead`'s own, set directly; no `al::Projection` wrapper is set per step |
| The game's camera | `CameraPoserKinopioBrigade` (turned by the right stick, the cross key, touch and gyro) | the right stick is read through `kp::getRightStick(int)`, returning `sead::Vector2f` in s0, s1 |
| Frame rate | 60 Hz, one step a frame | as the family |

## 2. The mechanisms, mapped

| Mechanism | How it carries over to this game | Where |
|---|---|---|
| Frame pacing / fixed timestep | The logic is a 60 Hz step per frame. At any cap but 60 the runtime takes `al::GameFrameworkNx::procFrame_` to give each host frame a number of 60 Hz steps from the clock, snapped to the cap's frame grid (0 on frames that only draw, 2 at 30, at most 3 catching up, a hitch counted as one; under a replay the grid alone) and runs `GameSystem::movement` that many times; `sead::ControllerMgr::calc` runs only on frames that step, and again before each further step of a frame, so a press triggers once and is never taken and cleared unseen. Cameras are interpolated above 60 only. The vsync event and the presents are paced at the cap (docs/runtime-interfaces.md 5c). At 60 a frame is a step; when the frames come slower than that and the game is a whole step behind the clock, a frame makes one or two more (`pacing::CatchUp`), so a slow graphics card costs frames and not the game's speed. | `runtime/game` overrides `procFrame`, `gameSystemMovement`, `controllerMgrCalc`; `runtime/pacing` |
| Auto exposure per step | `agl::pfx::AutoExposure::draw` blends the exposure on the GPU from the last result towards the picture's (`drawHistogramCalc`, by `BlendRateUp`/`BlendRateDown` at +0x870/+0x890, which `al::HdrCompose::movement` sets each step); `AutoExposure::calc` (from `al::LiveActorKit::preDrawGraphics` -> `GraphicsSystemInfo::preDrawGraphics` -> `HdrCompose::preDrawGraphics`) swaps the results after a draw. So it moves once a draw, at most once a step. At other caps: a frame of n steps draws with the rates as n blends (1 - (1 - rate)^n), and the camera's second `preDrawGraphics` keeps the swap as it was, so the frames between steps don't blend further. The kit's AutoExposure is `[[kit+0x20]+0x100]+0xe20`; its contexts (count +0x1d8, array +0x1e0, 0x1550 each) keep the swap at +0x1540 (read, write, drawn). | overrides `gameSystemMovement`, `kitPreDrawGraphics`; `blend_for_steps` |
| High-fps camera interpolation | Each view's `sead::LookAtCamera` in its `CameraPoseUpdater` is captured after the steps and drawn between the last two steps (pos, at, up lerped, the matrix rebuilt as `doUpdateMatrix` does, a cut of more than 1000 units or 30 degrees snapped), then restored before the next step; `al::LiveActorKit::preDrawGraphics` runs once per drawn frame, after the cameras are placed: it swaps the double-buffered `al::UniformBlock`s (`al::SimpleModelEnv::swapBuffer`), so run twice for one draw it would write into the half the previous frame's GPU work still reads (black, flickering objects). A step's own preparation waits until the frame's steps are done. | overrides `cameraDirectorUpdate` (which director), `kitPreDrawGraphics` (which kit); `lerp_camera`, `look_at_matrix` |
| High-fps skeletal interpolation | The same capture-lerp-restore over `nn::g3d::SkeletonObj` world matrices, at the nine model drawers' `draw`, with `alModelCafe` in place of the later model controller. Sites in the table; not installed yet (needs the game running to check the matrix layout per bone). | reference sites `modelCafeCalc`, `simpleModelUpdateWorldMatrix`, `skeletonCalculateWorldMtx`, `modelDrawer*` |
| Resolution / render-target scaling | The docked frame buffer's size is `initAgl`'s fourth and fifth arguments; the runtime can change them (`render_scale`). The 3D scene's buffers (`al::RenderVariables`: the G-buffer, the HDR scene, the light and effect buffers taken from the dynamic texture allocator) are the smaller of the view's size (`al::ViewRenderer::drawView` passes the 1920x1080 screen's viewport) and `al::GraphicsStressDirector::getBufferSizeX` / `Y`, the game's dynamic resolution: a quality level times 8 pixels, at most 1920x1080 docked (1280x720 handheld). So a larger frame buffer alone only stretched a 1080-line scene. The overrides give a whole-screen view the frame buffer's size, and keep the level but measure it against the frame buffer (`scene_buffer_size`): at x3 the scene is the frame buffer's size, and a course the game draws at 70% stays at 70% of it. | override `initAgl`, `stressBufferSizeX`, `stressBufferSizeY`, `renderVariablesCtor`; reference `initializeGraphicsSystem` |
| Aspect / ultrawide camera | Hor+: the frame buffer widened to the display's shape in `initAgl`, and every 16:9 `sead::PerspectiveProjection::set` given the display's aspect (its only callers are `CameraPoseUpdater::update` and the shooter camera; projections of other shapes, such as render-to-texture, are left). The vertical field of view is kept, so the sides show more. A field of view scale is the same hook. | override `perspectiveSet`; `plan_display`, `adjust_perspective` |
| Display buffers and the internal resolution | `Application::init` builds the framework's `CreateArg` with a 1920x1080 display size (ints, copied to the framework at +0xb4, +0xb8); `sead::GameFrameworkNx::initializeGraphicsSystem` makes the NVN window's textures at it (the frame buffer is copied into them by a bilinear full-screen draw and the host shows them). With a window, the frame buffers are sized from the picture's area on it times a factor (`internal_scale` / 100; integer scaling: the largest whole factor the effect textures' pool allows, so 3440x1440 at x4 asked gets x3, 10320x4320; the pool is sized from the game's measured use at 1080p, 52.74 MiB, a quarter more, times the area), and the display buffers are made the frame buffer's size: the game's copy is one to one and the presenter shrinks the whole picture to the display, by whole pixels for a whole factor (a 1080-line display buffer under a larger frame buffer drops most of its pixels, and integer scaling left bars around it). The handheld frame buffer is the docked one's size. Without a window (headless), the factor is of the game's 1080 lines and the display buffers are only widened to the display's shape. | override `initializeGraphicsSystem`, `initAgl`; `pick_scale`, `widen_display` |
| Ultrawide layout | The layouts are made for the 1920x1080 virtual screen and get their projection from it: `al::initDrawInfo` (the al layouts: a perspective from a rectangle, through `initDrawInfoDefault`, `LayoutKeeper::setupToUseLayoutDimensions`, `EuiScreen::doSetupDrawInfo_`) and `eui::SetupDrawInfoOrtho` (the eui screens: an ortho of the layout's size). A 16:9 rectangle or size is widened about its centre, so the HUD keeps its shape in the 16:9 middle (`hud = centre`). Then `nn::ui2d::Layout::CalculateImpl` and `eui::LayoutEx::CalculateImpl` (vtable only) place the panes: screen-sized panes widen (a fade covers the whole picture; with `edges`, the root and screen-sized containers too, so the panes the layouts anchor left or right (the parent-relative origin, pane+0x5b) reach the screen's edges), and with `edges` a pane measured from the centre that sits in a side quarter and is narrower than half the screen moves out by the extra width on its side, for that calculation only (its translation goes back after it). Layouts of other shapes (drawn into textures) are left. | overrides `alInitDrawInfo`, `euiSetupDrawInfoOrtho`, `ui2dLayoutCalculateImpl`, `euiLayoutCalculateImpl`; `widen_layout_rect`, `widen_layout_size`, `layout_pane` |
| Effect textures' pool | The screen-sized work textures of the effects (radial blur, bloom, light buffers ...) come from `agl::utl::DynamicTextureAllocator`, whose pool `agl::Initialize` makes at `InitArg`+0x28 (100 MiB for 1920x1080) from initAgl's heap. A larger frame buffer needs a pool larger by its area, or `alloc_` gets null and the game faults. The runtime grows the memory heap (`nn::os::SetMemoryHeapSize`, SDK table entry) and the root heap (`sead::GameFrameworkNx::initialize`'s `InitializeArg`) by the pool, makes a heap of its own at the root heap's end, and gives that and the larger size to `DynamicTextureAllocator::initialize`. The size is a signed 32-bit int there, so the pool stops at 2047 MiB and the internal resolution is limited past it (logged; the menu says so). Every drawn frame has to be prepared (`preDrawGraphics`), or the pool's per-frame textures are not given back. | overrides `frameworkInitialize`, `dynamicTextureAllocatorInit`; `texture_pool_for`, `scale_for_pool` |
| Glow at a higher resolution | `agl::pfx::Bloom::draw_` sizes its mips and Gaussian passes from the view's viewport scale (its contexts: count +0x580, array +0x588, 0xc98 each, the scale at +0xc50), so in a larger frame buffer the samples lie closer together on the screen and the glow is narrower than on the console. For the call the scale is measured against the console's 1080 (handheld 720) lines. | override `bloomDraw` |
| Dock / undock | `al::ApplicationMessageReceiver` reads `nn::oe::GetOperationMode` at start and then polls `nn::oe::TryPopNotificationMessage` every frame: 0x1F (operation mode changed) and 0x1E (performance mode changed) make it read the modes again, and `ProductSequence::update` picks the docked or the handheld frame buffer (both made at start) from them. The runtime posts both messages when the mode changes. | `runtime/src/hle_system.cpp` |
| Shadow resolution | `al::ShadowDirector::movement` gives `agl::sdw::ShadowMap::setSize` the stage's square every step (rounded to 8); `allocDepthBuffer` takes the depth buffers from agl's dynamic texture allocator at that size each frame, and the shadow pass's viewport follows it. The override multiplies it (`shadow_resolution` 200, 400), capped at 8192. | override `shadowMapSetSize`; `shadow_size` |
| Depth of field | `al::DepthOfFieldDrawer::draw` composes through `agl::pfx::DepthOfField::draw`/`drawCompose_`; turning it off is best done where the composite pass is recognised in the NVN layer (skipping the drawer may leave its target unwritten). | reference `dofDrawerDraw`, `pfxDofDraw`, `pfxDofDrawCompose` |
| HUD / layout system | `al::LayoutSystem::initEui` sets up `eui` and the fonts (section 3); `al::LayoutKit::draw` draws the HUD. | reference `layoutSystemInitEui`, `layoutKitDraw` |
| The game's pointer | Docked, `DrcAssistDirector::update` shows its gyro cursor while `kp::isGyroCursorAlwaysOn()` is true (a byte the game sets to 1 and never changes; `toggleGyroCursorAlwaysOn` has no callers), or while ZR or a touch is held. The runtime writes that byte every frame: 1 while the gamepad stick pointer is on and for two seconds after it was last active, 0 otherwise. Mouse input does not set this byte. The byte's address comes from the function's `adrp`/`ldrb`. | reference `gyroCursorAlwaysOn`; `gyro_cursor_flag_at`, `pointer_shown` |
| Mouse camera | The camera turns with `kp::getRightStick`; mouse motion is added to it as a stick deflection, taken once per logic step. A direct angle drive would go through `CameraPoserKinopioBrigade::calcBaseAngle` / `updateTouchRotate` (sites listed). | override `getRightStick`; `mouse_to_stick` |
| Sampler registration | `agl::driver::NVNMgr::registerSampler_` copies a sampler into a free slot of agl's table, registers it with the sampler pool and then sorts the table's whole list of entries by key (a hash of the sampler) with a shaker sort, under the device lock: in lifted code a tenth of the game thread in the first level. The runtime does the same steps natively, the sort by insertion into the same stable order by key (the game's sort swaps only neighbours out of order, so its result is that order). `TOAD_SAMPLER_HOOK=off` runs the game's own; `=verify` runs the game's own and checks every call against the override (`TOAD_SAMPLER_CASES` writes the sorted lists for `toad_game_test`); `TOAD_SAMPLER_STATS=1` logs calls, list lengths and time. | override `registerSampler`; `nx/game/samplers.h` |
| Sampler identity | agl's `registerSampler` finds a sampler it has registered by a 16-bit hash of the NVNsampler's bytes 8 to 0x60 and `nvnSamplerCompare`, and on a miss takes the next free slot of its table (a cursor that goes round). The NVN layer gives every sampler state one object and writes the state's words after the tag, so equal samplers have equal bytes, as the driver's do. When each `nvnSamplerInitialize` made a new object, nothing matched: some 140 registrations a frame went round the table every ~18 frames and took slots materials still drew with (the environment cube's sampler got a sampler clamped to one mip level of the cube, and the scene lost its ambient light for a few dozen frames at a time). | `SamplerInitialize` (runtime/src/nvn) |
| Textures over the same memory | agl draws the scene colour into a 2D array of one layer and also makes a 2D texture over the same memory. Textures of the same pool, offset, format and size whose targets differ only by a one-layer array share one renderer image (`render_texture`), as they share texels on the console. | `TextureInitialize` (runtime/src/nvn) |

### FSR 3 scene inputs

In docked captures of the opening and Pull-Up Stage, the RGB10A2 scene composite runs before UI draws into that same image. The later pass into the RGBA8 window image already sees the HUD.

The runtime captures the view and projection at `al::GraphicsSystemInfo::updateViewGpu`, the main depth buffer allocated by `al::RenderVariables`, and the colour target of `al::HdrCompose::draw`. The NVN bridge records the scene marker after the composite on the command buffer that bound that colour target. With FSR 3 enabled, the renderer jitters the scene viewport before the marker. It builds RG16F camera motion from consecutive view-projection matrices and depth, then estimates residual object motion by matching patches in consecutive scene images.

The temporal upscaler runs at the scene marker. The renderer puts its output back into the game's composite before the HUD and window pass. The optional frame generation pass uses the encoded HUD-free output, the finished game frame with its HUD, depth and motion. The presenter inserts the result between game frames when the frame cap and refresh rate permit. `TOAD_FSR3_TRACE=1` logs the capture dimensions, reads back the centre motion vector periodically, and records frame generation for headless replay when enabled.

### Calls the generated code makes directly

The lifter turns a `bl` to a known function into a direct C++ call, which does not pass through the dispatch table
where an override sits. Of the twenty-three overrides, five are only ever reached through vtables (`procFrame_`,
`GameSystem::movement`, `ControllerMgr::calc`, and the two layouts' `CalculateImpl`) and work by replacing their table
entry. The other eighteen are called directly: `kp::getRightStick` (5 call sites), `al::CameraDirector::update` (7),
`al::LiveActorKit::preDrawGraphics` (4), `sead::PerspectiveProjection::set` (2),
`agl::driver::NVNMgr::registerSampler_` (2, both in `registerSampler`), `al::GameFrameworkNx::initAgl` (1),
`sead::GameFrameworkNx::initializeGraphicsSystem` (1), `al::initDrawInfo` (3), `eui::SetupDrawInfoOrtho` (1),
`agl::sdw::ShadowMap::setSize` (1), `sead::GameFrameworkNx::initialize` (1),
`agl::utl::DynamicTextureAllocator::initialize` (1), `al::GraphicsStressDirector::getBufferSizeX` and `getBufferSizeY` (1 each), `al::RenderVariables::RenderVariables` (2), `al::GraphicsSystemInfo::updateViewGpu` (2), and `al::HdrCompose::draw` (1). For those the lifter has to emit
calls to these addresses through `nx::call` (the table), listed in `runtime/game/data/v130_dispatched.txt`.

## 3. Fonts

- `al::LayoutSystem::initEui` (0x418750) asks `nn::pl` for shared fonts of types 0, 1, 3, 4 and 5 (standard,
  simplified Chinese, traditional Chinese, Korean, Nintendo extension), in three orders by language (the table at
  main+0xd4d7b0: {0,1,3,4,5}, {1,0,3,4,5}, {3,0,1,4,5}); type 2 is never asked for. For each it polls
  `GetSharedFontLoadState` until it is 1 (loaded), sleeping between polls, then stores `GetSharedFontAddress` and
  `GetSharedFontSize`.
- Each is marked format 0 (TrueType), so `nn::font::TextureCache::Initialize` gives the address straight to
  `nn::fontll::ScalableFontEngine::LoadFont`: `ScalableFontEngineHelper::Decode` (BFTTF) is only called for
  formats 2 and 3. So the fonts must be plain TrueType at the address.
- `nn::fontll` is the SDK's own (all 24 functions `main` imports are defined in `sdk`, lifted with it): a font
  rasteriser with nothing of the system behind it. It stays lifted; no host replacement is needed.
- The game's own text fonts are its RomFS `FontData.szs` archives (bffnt), per language; the shared fonts are for
  what `eui` draws with scalable fonts.

`runtime/font` answers the three `nn::pl` functions: every type loaded at once, its font from the player's fonts
folder (`shared_N.ttf`, the console's own BFTTF file for the type as dumped by the player, `shared.ttf`),
`TOAD_SHARED_FONT`, or a font of the host system, in guest memory behind a plain BFTTF header. BFTTF is decoded as
the SDK's `Decode` does it (sdk+0x19da40: keys 0x49621806 and 0xA6018502). No font of Nintendo's is in the
repository.

## 4. The hook table (1.3.0)

`main`'s segment sizes pick the table (text 0x6c09d0, ro 0x8a5c04). Every site is looked up by its mangled name;
one found anywhere but its 1.3.0 offset is left alone. `override`: installed by `runtime/game`; `reference`: found
and documented for the next steps, nothing installed. `toad_game_symbols_test` checks every row against the lifter's
symbol table of the player's own `main`.

| Id | Mechanism | Use | Address | Size | Function |
|---|---|---|---|---|---|
| `procFrame` | FramePacing | override | `main+0x40cc50` | 348 | `al::GameFrameworkNx::procFrame_()` |
| `procDraw` | FramePacing | reference | `main+0x40cdb0` | 384 | `al::GameFrameworkNx::procDraw_()` |
| `waitForGpuDone` | FramePacing | reference | `main+0x40cf30` | 332 | `al::GameFrameworkNx::waitForGpuDone_()` |
| `present` | FramePacing | reference | `main+0x40d080` | 36 | `al::GameFrameworkNx::present_()` |
| `setVBlankWaitInterval` | FramePacing | reference | `main+0x53a080` | 44 | `sead::GameFrameworkNx::setVBlankWaitInterval(unsigned int)` |
| `waitVsyncEvent` | FramePacing | reference | `main+0x53a740` | 144 | `sead::GameFrameworkNx::waitVsyncEvent_()` |
| `gameSystemMovement` | FramePacing | override | `main+0x26abc0` | 56 | `GameSystem::movement()` |
| `gameSystemDrawMain` | FramePacing | reference | `main+0x26ac00` | 108 | `GameSystem::drawMain()` |
| `controllerMgrCalc` | FramePacing | override | `main+0x56a3b0` | 164 | `sead::ControllerMgr::calc()` |
| `kitPreDrawGraphics` | Interpolation | override | `main+0x309100` | 28 | `al::LiveActorKit::preDrawGraphics()` |
| `kitUpdateGraphics` | Interpolation | reference | `main+0x3090b0` | 72 | `al::LiveActorKit::updateGraphics()` |
| `kitClearGraphicsRequest` | Interpolation | reference | `main+0x3090a0` | 16 | `al::LiveActorKit::clearGraphicsRequest()` |
| `sceneGetCameraDirector` | Interpolation | reference | `main+0x38cf90` | 12 | `al::Scene::getCameraDirector() const` |
| `cameraDirectorUpdate` | Interpolation | override | `main+0x2af120` | 140 | `al::CameraDirector::update()` |
| `cameraPoseUpdaterUpdate` | Interpolation | reference | `main+0x2b5c00` | 200 | `al::CameraPoseUpdater::update()` |
| `lookAtUpdateMatrix` | Interpolation | reference | `main+0x56c000` | 456 | `sead::LookAtCamera::doUpdateMatrix(sead::Matrix34<float>*) const` |
| `modelCafeCalc` | Interpolation | reference | `main+0x356260` | 348 | `alModelCafe::calc(sead::Matrix34<float> const&, sead::Vector3<float> const&)` |
| `simpleModelUpdateWorldMatrix` | Interpolation | reference | `main+0x35f2d0` | 348 | `al::SimpleModelG3D::updateWorldMatrix(sead::Matrix34<float> const&, sead::Vector3<float> const&)` |
| `skeletonCalculateWorldMtx` | Interpolation | reference | `main+0x4b7b30` | 76 | `nn::g3d::SkeletonObj::CalculateWorldMtx(nn::util::neon::MatrixRowMajor4x3fType const&)` |
| `modelDrawerCubeMap` | Interpolation | reference | `main+0x356750` | 220 | `al::ModelDrawerCubeMap::draw() const` |
| `modelDrawerDeferred` | Interpolation | reference | `main+0x358790` | 344 | `al::ModelDrawerDeferred::draw() const` |
| `modelDrawerDeferredFootPrint` | Interpolation | reference | `main+0x3589d0` | 184 | `al::ModelDrawerDeferredFootPrint::draw() const` |
| `modelDrawerDeferredSilhouette` | Interpolation | reference | `main+0x358c70` | 232 | `al::ModelDrawerDeferredSilhouette::draw() const` |
| `modelDrawerDeferredSky` | Interpolation | reference | `main+0x358e10` | 196 | `al::ModelDrawerDeferredSky::draw() const` |
| `modelDrawerDepthOnly` | Interpolation | reference | `main+0x359190` | 216 | `al::ModelDrawerDepthOnly::draw() const` |
| `modelDrawerDepthShadow` | Interpolation | reference | `main+0x359460` | 268 | `al::ModelDrawerDepthShadow::draw() const` |
| `modelDrawerForward` | Interpolation | reference | `main+0x359920` | 316 | `al::ModelDrawerForward::draw() const` |
| `modelDrawerInvincible` | Interpolation | reference | `main+0x359c10` | 336 | `al::ModelDrawerInvincible::draw() const` |
| `initAgl` | Resolution | override | `main+0x40c230` | 1608 | `al::GameFrameworkNx::initAgl(sead::Heap*, int, int, int, int, int, int)` |
| `initializeGraphicsSystem` | Resolution | override | `main+0x539680` | 2368 | `sead::GameFrameworkNx::initializeGraphicsSystem(sead::Heap*, sead::Vector2<float> const&)` |
| `renderVariablesCtor` | Resolution | override | `main+0x3fb7f0` | 412 | `al::RenderVariables::RenderVariables(al::GraphicsSystemInfo*, al::LiveActorKit*, al::SimpleModelEnv const*, int, int, int, bool, bool, bool)` |
| `layerRendererSetDisplayInfo` | Resolution | reference | `main+0x652050` | 68 | `agl::lyr::Renderer::CreateArg::setDisplayInfo(int, sead::Vector2<int> const&, sead::Vector2<int> const&)` |
| `renderDisplayInitialize` | Resolution | reference | `main+0x6543e0` | 852 | `agl::lyr::RenderDisplay::initialize(int, sead::SafeStringBase<char> const&, sead::Vector2<int> const&, sead::Vector2<int> const&, sead::LogicalFrameBuffer*, int, int, bool, sead::Heap*)` |
| `stressBufferSizeX` | Resolution | override | `main+0x2d71f0` | 208 | `al::GraphicsStressDirector::getBufferSizeX() const` |
| `stressBufferSizeY` | Resolution | override | `main+0x2d72c0` | 188 | `al::GraphicsStressDirector::getBufferSizeY() const` |
| `shadowMapSetSize` | Resolution | override | `main+0x696830` | 36 | `agl::sdw::ShadowMap::setSize(sead::Vector2<int> const&)` |
| `perspectiveSet` | Aspect | override | `main+0x56fff0` | 112 | `sead::PerspectiveProjection::set(float, float, float, float)` |
| `perspectiveSetFovy` | Aspect | reference | `main+0x56feb0` | 92 | `sead::PerspectiveProjection::setFovy_(float)` |
| `perspectiveSetTBLR` | Aspect | reference | `main+0x570400` | 212 | `sead::PerspectiveProjection::setTBLR(float, float, float, float)` |
| `orthoSetByViewport` | Aspect | reference | `main+0x5707e0` | 68 | `sead::OrthoProjection::setByViewport(sead::Viewport const&)` |
| `dofDrawerDraw` | DepthOfField | reference | `main+0x372ca0` | 112 | `al::DepthOfFieldDrawer::draw(int, agl::RenderBuffer const&, agl::TextureData const&, sead::Projection const&, float, float, bool, agl::ShaderMode) const` |
| `dofDrawerUpdate` | DepthOfField | reference | `main+0x372d10` | 892 | `al::DepthOfFieldDrawer::update()` |
| `pfxDofDraw` | DepthOfField | reference | `main+0x660930` | 984 | `agl::pfx::DepthOfField::draw(agl::DrawContext*, int, agl::RenderBuffer const&, agl::TextureData const&, bool, float, float) const` |
| `pfxDofDrawCompose` | DepthOfField | reference | `main+0x661840` | 1236 | `agl::pfx::DepthOfField::drawCompose_(agl::DrawContext*, agl::pfx::DepthOfField::DrawArg const&) const` |
| `layoutKitDraw` | Layout | reference | `main+0x2f4ba0` | 16 | `al::LayoutKit::draw(char const*) const` |
| `ui2dLayoutDraw` | Layout | reference | `main+0x4d7630` | 96 | `nn::ui2d::Layout::Draw(nn::ui2d::DrawInfo&, nn::gfx::CommandBuffer&)` |
| `ui2dCalculateGlobalMatrix` | Layout | reference | `main+0x4d63b0` | 76 | `nn::ui2d::Layout::CalculateGlobalMatrix(nn::ui2d::DrawInfo&, bool)` |
| `layerCalc` | Layout | reference | `main+0x657e60` | 3460 | `agl::lyr::Layer::calc_(sead::Controller const*, int, bool)` |
| `layerGetRenderProjection` | Layout | reference | `main+0x657cc0` | 48 | `agl::lyr::Layer::getRenderProjection() const` |
| `alInitDrawInfo` | Layout | override | `main+0x413b10` | 420 | `al::initDrawInfo(nn::ui2d::DrawInfo*, nn::ui2d::GraphicsResource*, nn::font::Rectangle const&)` |
| `euiSetupDrawInfoOrtho` | Layout | override | `main+0x6a1e60` | 200 | `eui::SetupDrawInfoOrtho(nn::ui2d::DrawInfo*, nn::ui2d::Size const&)` |
| `ui2dLayoutCalculateImpl` | Layout | override | `main+0x4d74e0` | 108 | `nn::ui2d::Layout::CalculateImpl(nn::ui2d::DrawInfo&, bool)` |
| `euiLayoutCalculateImpl` | Layout | override | `main+0x6ab980` | 124 | `eui::LayoutEx::CalculateImpl(nn::ui2d::DrawInfo&, bool)` |
| `getRightStick` | CameraInput | override | `main+0x27bc00` | 560 | `kp::getRightStick(int)` |
| `cameraInputStickDir` | CameraInput | reference | `main+0x27c620` | 2600 | `kp::tryGetKinopioCameraInputStickDir(GameDataHolder*, sead::Vector2<float>*, int, int, bool, bool, bool)` |
| `brigadeCameraUpdate` | CameraInput | reference | `main+0x1de30` | 980 | `CameraPoserKinopioBrigade::update()` |
| `brigadeCalcBaseAngle` | CameraInput | reference | `main+0x1ec10` | 1840 | `CameraPoserKinopioBrigade::calcBaseAngle()` |
| `brigadeUpdateTouchRotate` | CameraInput | reference | `main+0x21fa0` | 696 | `CameraPoserKinopioBrigade::updateTouchRotate()` |
| `gyroCursorAlwaysOn` | CameraInput | reference | `main+0x27dd90` | 12 | `kp::isGyroCursorAlwaysOn()` |
| `layoutSystemInitEui` | Fonts | reference | `main+0x418750` | 3228 | `al::LayoutSystem::initEui()` |
| `registerSampler` | Performance | override | `main+0x5accf0` | 792 | `agl::driver::NVNMgr::registerSampler_(int, NVNsampler const*, unsigned int)` |

## 5. For the runtime

- After `nx::load_modules`, before the static constructors: `nx::game::install_hooks()`; then `set_settings` from
  the player's settings (frame rate the presenter aims for, interpolation, display aspect, render scale, field of
  view, mouse camera) and `add_mouse_motion` from the platform's relative mouse motion.
- Before the game starts: `nx::font::set_font_dirs({<data folder>/fonts})`; link `toad_font_hle`'s object so its
  `NX_HLE` registrations are kept.
- The lifter: calls to the addresses in `runtime/game/data/v130_dispatched.txt` go through `nx::call`.
