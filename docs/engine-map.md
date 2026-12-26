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
| Model drawers | 9 kinds | not needed for the interpolation: the bones are put between steps before any of them draws |
| Camera step | `al::CameraDirector::update` -> `CameraPoseUpdater::update` -> `sead::PerspectiveProjection::set` | the projection is `sead`'s own, set directly; no `al::Projection` wrapper is set per step |
| The game's camera | `CameraPoserKinopioBrigade` (turned by the right stick, the cross key, touch and gyro) | the right stick is read through `kp::getRightStick(int)`, returning `sead::Vector2f` in s0, s1 |
| Frame rate | 60 Hz, one step a frame | as the family |

## 2. The mechanisms, mapped

| Mechanism | How it carries over to this game | Where |
|---|---|---|
| Frame pacing / fixed timestep | The logic is a 60 Hz step per frame. At any cap but 60 the runtime takes `al::GameFrameworkNx::procFrame_` to give each host frame a number of 60 Hz steps from the clock, snapped to the cap's frame grid (0 on frames that only draw, 2 at 30, at most 3 catching up, a hitch counted as one; under a replay the grid alone) and runs `GameSystem::movement` that many times; `sead::ControllerMgr::calc` runs only on frames that step, and again before each further step of a frame, so a press triggers once and is never taken and cleared unseen. Cameras are interpolated above 60 only. The vsync event and the presents are paced at the cap (docs/runtime-interfaces.md 5c). At 60 a frame is a step; when the frames come slower than that and the game is a whole step behind the clock, a frame makes one or two more (`pacing::CatchUp`), so a slow graphics card costs frames and not the game's speed. | `runtime/game` overrides `procFrame`, `gameSystemMovement`, `controllerMgrCalc`; `runtime/pacing` |
| Music and effects apart | Two sound archives, each with its own `nn::atk::SoundArchivePlayer` inside an `al::SeadAudioPlayer`: the effects' is `[[[GameSystem+0x20]+0x38]]+0x38` (the `sead::AudioMgr`'s), the music's `[[GameSystem+0x20]+0x38]+0x40` (the sub-archive's, `al::AudioSystem::initSystemInfo`). Its `SoundPlayer`s (count +0x48, table +0x50, 0x88 each) have a volume at +0x4c that multiplies every sound of theirs (`BasicSound::CalculateVolume`) and that the game never sets. | overrides `gameSystemMovement` (after the step, when a volume changed) |
| Auto exposure per step | `agl::pfx::AutoExposure::draw` blends the exposure on the GPU from the last result towards the picture's (`drawHistogramCalc`, by `BlendRateUp`/`BlendRateDown` at +0x870/+0x890, which `al::HdrCompose::movement` sets each step); `AutoExposure::calc` (from `al::LiveActorKit::preDrawGraphics` -> `GraphicsSystemInfo::preDrawGraphics` -> `HdrCompose::preDrawGraphics`) swaps the results after a draw. So it moves once a draw, at most once a step. At other caps: a frame of n steps draws with the rates as n blends (1 - (1 - rate)^n), and the camera's second `preDrawGraphics` keeps the swap as it was, so the frames between steps don't blend further. The kit's AutoExposure is `[[kit+0x20]+0x100]+0xe20`; its contexts (count +0x1d8, array +0x1e0, 0x1550 each) keep the swap at +0x1540 (read, write, drawn). | overrides `gameSystemMovement`, `kitPreDrawGraphics`; `blend_for_steps` |
| High-fps camera interpolation | Each view's `sead::LookAtCamera` in its `CameraPoseUpdater` is captured after the steps and drawn between the last two steps (pos, at, up lerped, the matrix rebuilt as `doUpdateMatrix` does, a cut of more than 1000 units or 30 degrees snapped; the field of view its `sead::PerspectiveProjection`, at the updater's +0x88, was last set to likewise, a jump of more than 6 degrees snapped), then restored before the next step; `al::LiveActorKit::preDrawGraphics` runs once per drawn frame, after the cameras are placed: it swaps the double-buffered `al::UniformBlock`s (`al::SimpleModelEnv::swapBuffer`), so run twice for one draw it would write into the half the previous frame's GPU work still reads (black, flickering objects). A step's own preparation waits until the frame's steps are done. | overrides `cameraDirectorUpdate` (which director), `kitPreDrawGraphics` (which kit); `lerp_camera`, `look_at_matrix` |
| High-fps layouts tied to a place | The game places a coin's number, the players' signs, the staff roll's names and the cursor's picture once a step by their layout's root pane. Above 60 with interpolation each layout's root is drawn between its last two places (as the camera is; a jump of more than an eighth of the layout's width, a cut and the first appearance snap), and the cursor runs ahead of its newest place towards the next one, so that it doesn't lag behind the hand. Nothing is changed at 60. | overrides `ui2dLayoutCalculateImpl`, `euiLayoutCalculateImpl`, `touchEffectShow`, `gameSystemMovement`; `lerp_place`, `cursor_next` |
| High-fps skeletal interpolation (off unless asked for: `interpolate_models`) | `alModelCafe::calc` leaves each model's bones of the step in its skeleton (`nn::g3d::SkeletonObj` +0x20: 64 bytes a bone, three axes and the position) and copies them to the half of its buffers that `SimpleModelG3D` +0x38 points to (`updateGPUBuffer`). The runtime keeps the bones of the last two steps of every model the last step calculated; each drawn frame gets the bones between them (`lerp_bones`: a turning axis keeps its length, one that turned a right angle or more snaps, a model that moved more than 300 units jumped) through the same `updateGPUBuffer`, into the half the frame before doesn't use, and the skeleton its own back at once. Positions the game computes itself (blob shadows, effects, sounds) stay at the steps. | overrides `modelCafeCalc`, `gameSystemMovement`; reference `modelUpdateBuffer` |
| Double buffers in frames of several steps | Models and uniform blocks have two halves, turned once a step (`SimpleModelG3D::swapGPUBuffer`, `al::UniformBlock::swap`). Two steps in one frame (30 fps, catching up) turned them back to the half the renderer still reads for the frame before, so within a frame's steps each is turned once. | overrides `modelSwapBuffer`, `uniformBlockSwap` |
| The effects' buffers in frames that only draw | `nn::vfx` takes each view's constants (`System::SetViewParam`, for every group drawn), its shaders' and its strips' vertices from a `TemporaryBuffer` of 512 KiB, one of three. `al::EffectSystem::preprocess` begins the next once a step (`System::SwapBuffer`). Frames that only draw used up the same one; when it is full, `Map` fails and the view is left out, so the effects stood in the picture where an older view had them (photo mode, turned). Such a frame now begins the next too, and several steps in one frame begin one. | override `vfxSwapBuffer` |
| Resolution / render-target scaling | The docked frame buffer's size is `initAgl`'s fourth and fifth arguments; the runtime can change them (`render_scale`). The 3D scene's buffers (`al::RenderVariables`: the G-buffer, the HDR scene, the light and effect buffers taken from the dynamic texture allocator) are the smaller of the view's size (`al::ViewRenderer::drawView` passes the 1920x1080 screen's viewport) and `al::GraphicsStressDirector::getBufferSizeX` / `Y`, the game's dynamic resolution: a quality level times 8 pixels, at most 1920x1080 docked (1280x720 handheld). So a larger frame buffer alone only stretched a 1080-line scene. The overrides give a whole-screen view the frame buffer's size, and keep the level but measure it against the frame buffer (`scene_buffer_size`; multiples of 8 only below the full level, or the scene would be stretched by a few lines): at x3 the scene is the frame buffer's size, and a course the game draws at 70% stays at 70% of it. The view is widened along each axis by itself (a 2560x1080 frame buffer is only wider than the game's). With an internal resolution under 100% the scene follows the smaller frame buffer as well; at 100% in a window of fewer lines than the game's it keeps the game's own and is shrunk. | override `initAgl`, `stressBufferSizeX`, `stressBufferSizeY`, `renderVariablesCtor`; reference `initializeGraphicsSystem` |
| Aspect / ultrawide camera | Hor+: the frame buffer widened to the display's shape in `initAgl`, and every 16:9 `sead::PerspectiveProjection::set` given the display's aspect (its only callers are `CameraPoseUpdater::update` and the shooter camera; projections of other shapes, such as render-to-texture, are left). The vertical field of view is kept, so the sides show more. A field of view scale is the same hook. While the game draws for the goggles (`VRDirector::sInstance`, the byte at +0x20) both are left out, here and for the layouts: `CameraPoseUpdater::update` sets the lenses' own 89.43 degrees (`VRDirector::FOV`) then, and each eye's picture is a square. | override `perspectiveSet`; `plan_display`, `adjust_perspective` |
| Display buffers and the internal resolution | `Application::init` builds the framework's `CreateArg` with a 1920x1080 display size (ints, copied to the framework at +0xb4, +0xb8); `sead::GameFrameworkNx::initializeGraphicsSystem` makes the NVN window's textures at it (the frame buffer is copied into them by a bilinear full-screen draw and the host shows them). With a window, the frame buffers are sized from the picture's area on it times a factor (`internal_scale` / 100; integer scaling: the largest whole factor the effect textures' pool allows, so 3440x1440 at x4 asked gets x3, 10320x4320; the pool is sized from the game's measured use at 1080p, 52.74 MiB, a quarter more, times the area), and the display buffers are made the frame buffer's size: the game's copy is one to one and the presenter shrinks the whole picture to the display, by whole pixels for a whole factor (a 1080-line display buffer under a larger frame buffer drops most of its pixels, and integer scaling left bars around it). The handheld frame buffer is the docked one's size. Without a window (headless), the factor is of the game's 1080 lines and the display buffers are only widened to the display's shape. | override `initializeGraphicsSystem`, `initAgl`; `pick_scale`, `widen_display` |
| Ultrawide layout | The layouts are made for the 1920x1080 virtual screen and get their projection from it: `al::initDrawInfo` (the al layouts: a perspective from a rectangle, through `initDrawInfoDefault`, `LayoutKeeper::setupToUseLayoutDimensions`, `EuiScreen::doSetupDrawInfo_`) and `eui::SetupDrawInfoOrtho` (the eui screens: an ortho of the layout's size). A 16:9 rectangle or size is widened about its centre, so the HUD keeps its shape in the 16:9 middle (`hud = centre`). Then `nn::ui2d::Layout::CalculateImpl` and `eui::LayoutEx::CalculateImpl` (vtable only) place the panes. Nearly every layout hangs from a small empty pane in the middle, so the whole tree is walked and what belongs to an edge is named (`kEdgePanes`, by its parent's name and its own); pictures that lie across the whole screen are widened, a closing round hole is made larger as a whole. Translations and scales go back after the calculation, widths stay (`Draw` reads them). [What becomes of each layout](#the-layouts-on-a-wide-screen). Layouts of other shapes (drawn into textures) are left. | overrides `alInitDrawInfo`, `euiSetupDrawInfoOrtho`, `ui2dLayoutCalculateImpl`, `euiLayoutCalculateImpl`; `widen_layout_rect`, `widen_layout_size`, `plan_pane` |
| 3D places in the layouts | `al::calcLayoutPosFromWorldPos` and its relations project a place in the scene to the layouts' units, and `al::calcTouchLayoutPos` a finger (sead's pointer: 1280 for the whole picture): both take the picture's width for 1280 units. On a wider picture it has `hud_widen` times as many, so the results are multiplied, and `al::getLayoutDisplayWidth` answers with the wider number where it stands for the screen's edges (`PlayerIDIcon`, `GuideFrameOut`, the 2D effects' projections). The cursor (`DrcAssistDirector::update`) counts in the picture's 1280: its ray into the scene needs nothing, its picture (`TouchEffect::tryShowEffect`) the same factor. Not for the goggles. | overrides `layoutPosFromWorld`, `layoutPosFromWorldClamped`, `layoutPosFromWorldInfo`, `layoutPosFromWorldInfo3`, `touchLayoutPos`, `layoutDisplayWidth`, `touchEffectShow` |
| Effect textures' pool | The screen-sized work textures of the effects (radial blur, bloom, light buffers ...) come from `agl::utl::DynamicTextureAllocator`, whose pool `agl::Initialize` makes at `InitArg`+0x28 (100 MiB for 1920x1080) from initAgl's heap. A larger frame buffer needs a pool larger by its area, or `alloc_` gets null and the game faults. The runtime grows the memory heap (`nn::os::SetMemoryHeapSize`, SDK table entry) and the root heap (`sead::GameFrameworkNx::initialize`'s `InitializeArg`) by the pool, makes a heap of its own at the root heap's end, and gives that and the larger size to `DynamicTextureAllocator::initialize`. The size is a signed 32-bit int there, so the pool stops at 2047 MiB and the internal resolution is limited past it (logged; the menu says so). Every drawn frame has to be prepared (`preDrawGraphics`), or the pool's per-frame textures are not given back. | overrides `frameworkInitialize`, `dynamicTextureAllocatorInit`; `texture_pool_for`, `scale_for_pool` |
| Glow at another resolution | `agl::pfx::Bloom::draw_` sizes its mips and Gaussian passes from the view's viewport scale (its contexts: count +0x580, array +0x588, 0xc98 each, the scale at +0xc50), so in a scene of more lines the samples lie closer together on the screen and the glow is narrower than on the console, in one of fewer wider. For the call the scale is divided by the lines the view is drawn at over the lines the console would draw it at just then (kept per view from `al::RenderVariables`'s constructor, so adaptive resolution, FSR 3 and the game's own dynamic resolution count; mirrors have the console's size). | override `bloomDraw`; `effect_lines` |
| Rays, streaks and outlines at another resolution | The shaders' sources are in the game's files (`ShaderData/*.szs`, the `.sharc` beside each `.sharcb`). `GodRay.wusl` steps from pixel to centre by `uBlurPower` (the director's +0x248) pixels, `LightStreak.wusl` by the length (+0x1a8) times 4 to the pass's power; both are made longer for the call by the view's lines over the console's, as for the glow. `EdgeEffect.wusl` compares a pixel with its neighbours at 1 / the size `agl::TextureData` gives (+0x30, +0x32): for the call it says the console's. `NeonDrawer`'s outlines use 1/1920 and 1/1080 by constants and need nothing. | overrides `godRayDraw`, `lightStreakDraw`, `edgeDrawerDraw`; `effect_lines` |
| The goggles' pictures | `VRDirector::initializeOffscreenRender` (from `initVR`, after `initAgl`) makes an `agl::RenderBuffer` and a colour texture of 680x680 for each eye by constants; the view's box is at +0x2c0. Within it the runtime gives the calls that make them 680 times the frame buffer's lines over 1080, from the effect textures' heap, which is grown by them (some 20 MiB at twice the lines). An internal resolution at or under the console's leaves them. | overrides `vrOffscreen`, `renderBufferCtor`, `textureInitialize`, `gpuMemAlloc`; `vr_eye_size`, `vr_eyes_bytes` |
| Dock / undock | `al::ApplicationMessageReceiver` reads `nn::oe::GetOperationMode` at start and then polls `nn::oe::TryPopNotificationMessage` every frame: 0x1E (operation mode changed) and 0x1F (performance mode changed) make it read the modes again, and `ProductSequence::update` picks the docked or the handheld frame buffer (both made at start) from them. The runtime posts both messages when the mode changes. | `runtime/src/hle_system.cpp` |
| Shadow resolution | `al::ShadowDirector::movement` gives `agl::sdw::ShadowMap::setSize` the stage's square every step (rounded to 8); `allocDepthBuffer` takes the depth buffers from agl's dynamic texture allocator at that size each frame, and the shadow pass's viewport follows it. The override multiplies it (`shadow_resolution` 200, 400), capped at 8192, at the graphics card's largest image and at what the pool has room for: up to three layers of 32 bits a texel, 768 MiB at 8192. The pool is made for the setting at the start (`pool_with_shadows`); a larger setting chosen while playing goes as far as that pool does (`shadow_room`) until the next start. | override `shadowMapSetSize`; `shadow_size`, `shadow_room`, `pool_with_shadows` |
| Depth of field | `al::DepthOfFieldDrawer::draw` composes through `agl::pfx::DepthOfField::draw`/`drawCompose_`; its blur is a level of a chain of halved pictures ("Blur level", +0x238 of the view's parameters; the courses use 0.1 to 2.5), so twice the lines halved it on the screen: for the call the level gets the binary logarithm of the same ratio as the glow's. Turning it off is best done where the composite pass is recognised in the NVN layer (skipping the drawer may leave its target unwritten). | override `pfxDofDraw`; `dof_blur_level`; reference `dofDrawerDraw`, `pfxDofDrawCompose` |
| HUD / layout system | `al::LayoutSystem::initEui` sets up `eui` and the fonts (section 3); `al::LayoutKit::draw` draws the HUD. While the `hide_hud` control is held, `hook_layout_draw` leaves `nn::ui2d::Layout::Draw` out. | override `ui2dLayoutDraw`; reference `layoutSystemInitEui`, `layoutKitDraw` |
| Camera shake | `al::CameraPoseUpdater`+0x178 is its `al::CameraShaker`: the frames counted (+0) and the shake running (+8, its length at +8 of it). `CameraShaker::update` moves the projection's middle; past the length it puts it back and forgets the shake. With `camera_shake` off the count is set to the length before `al::CameraDirector::update`, so the game's own ending runs before a shake is seen. | override `cameraDirectorUpdate` |
| Photo mode | `nx::game::set_photo`: every frame is one that only draws (as those between steps above 60), with the scene's own camera replaced by the player's; the layouts aren't drawn and the controllers aren't sampled. The camera turns, tilts and nears about the actor the game's camera follows (`al::CameraDirector`+0x30, the `al::CameraTargetHolder`: `getTopTarget`; `photo_pivot`), who keeps his place in the picture; the camera's own `at` can lie right before it. It ends by itself without a scene and in the goggles. The game has already left out what its own camera didn't see (`al::ClippingJudge`, in the step), so models beyond that picture can be missing. | overrides `procFrame`, `gameSystemMovement`, `ui2dLayoutDraw` |
| Flashes | No option lessens them: the game has no one place for them. White flashes are effect files and layout animations, each with its own colours; in code there are only the fades (`al::ScreenFader`, the `Wipe` layouts), which are not flashes. | none |
| The card with a course's name | `ProductStateStage::exeLoadStage` (`main+0x2587b0`) lets a course begin once the thread that loads it has ended and `WipeStart::isCloseEnd` (`main+0xf13d0`) says so: the card's CloseEnd nerve (`main+0xfafa78`, executed at `main+0xf18a0`) has stood 150 frames, 210 before hide-and-seek. With `short_course_card` that count is set on after 30 frames, so the card stands as long as loading lasts. On a quick computer the 150 frames are longer than the loading. | `install_course_card` |
| The game's pointer | Docked, `DrcAssistDirector::update` shows its gyro cursor while `kp::isGyroCursorAlwaysOn()` is true (a byte the game sets to 1 and never changes; `toggleGyroCursorAlwaysOn` has no callers), or while ZR or a touch is held. The runtime writes that byte every frame: 1 while the gamepad stick pointer is on and for two seconds after it was last active, 0 otherwise. Mouse input does not set this byte. The byte's address comes from the function's `adrp`/`ldrb`. | reference `gyroCursorAlwaysOn`; `gyro_cursor_flag_at`, `pointer_shown` |
| Turning the camera | `CameraPoserKinopioBrigade::calcBaseAngle` (the courses) and `CameraPoserSubjective::update` (the first-person view) ask `kp::isPadHoldCrossRightStick` before they take `kp::getRightStick`, so motion of the mouse says yes there. `calcBaseAngle` turns by the larger axis alone and by nothing within 0.3 of the middle: with a mouse, or a sensitivity other than 100 %, it gets a full stick to the side, which shows whether the camera may turn, which way and how far, and the turn (yaw +0xf4, pitch +0xf0 within +0xe8..+0xec less +0x100) is made from the stick's and the mouse's own amounts. The course's opening and the hint for turning ask for the stick too and get it without the mouse. | overrides `brigadeCalcBaseAngle`, `subjectiveUpdate`, `padHoldRightStick`, `getRightStick`; `mouse_to_stick`, `camera_stick_turn`, `camera_pitch` |
| What counts drawn frames | Followed through every call from the draws (`GameSystem::drawMain`, the scenes', `al::ViewRenderer::drawView`, all functions named draw) and from `preDrawGraphics`, looking for a value read, changed and written back: apart from the double buffers, the auto exposure and lists emptied in the draw, only `al::ScreenFader` (the black over a lost try, 30 frames) counts there. Everything else moves in `GameSystem::movement`, once a step; the sounds' fades too (`al::AudioSystem::update`). | override `screenFaderUpdate` |
| Sampler registration | `agl::driver::NVNMgr::registerSampler_` copies a sampler into a free slot of agl's table, registers it with the sampler pool and then sorts the table's whole list of entries by key (a hash of the sampler) with a shaker sort, under the device lock: in lifted code a tenth of the game thread in the first level. The runtime does the same steps natively, the sort by insertion into the same stable order by key (the game's sort swaps only neighbours out of order, so its result is that order). `TOAD_SAMPLER_HOOK=off` runs the game's own; `=verify` runs the game's own and checks every call against the override (`TOAD_SAMPLER_CASES` writes the sorted lists for `toad_game_test`); `TOAD_SAMPLER_STATS=1` logs calls, list lengths and time. | override `registerSampler`; `nx/game/samplers.h` |
| Sensors | `al::HitSensorDirector::executeHitCheckGroup` tests every sensor of one group against every one of another, with calls for each pair. The runtime does it by hand, eight pairs side by side, to the same bits (floats added in the game's order, what isn't a number counted as a hit as the game does). Against the lifted code on a PC (`-march=native`): groups of up to 3 sensors the same, up to 12 a third of the time, up to 60 a tenth. The game's own is 1.1 % of the game's thread in CityWorld and TruckCave and 0.3 % in BossFire3. `TOAD_NATIVE=off` runs the game's own; `=check` runs both ways, compares every call, keeps the game's answer and logs the count every 1024 frames. | `nx/game/native.h` |
| Packed files | Everything the game loads (`*.szs`, "Yaz0") goes through sead's `SZSDecompressor::streamDecomp` (piece by piece, on the loading threads) or `decodeSZSNxAsm64_` (a whole file in memory), a byte at a time: in lifted code half of all the game's own work until the title. The runtime unpacks natively, with the same context between pieces and the same results (`-1`: more data than the header says, `-2`: a copy past the end); the header is left to the game's. `TOAD_SZS_HOOK=off` runs the game's own. | override `szsDecode`, `szsStream`; `nx/game/szs.h` |
| Shader archives | `agl::ShaderProgramArchive::createWithOption` gives each stage of each program variation its binary by number, and for every one walks the archive's list of binaries from the first (each holds the distance to the next): a third of the game thread's time from its first instruction to the first picture. The override does the same steps with the way so far kept. `TOAD_ARCHIVE_HOOK=off` runs the game's own. | override `createWithOption` |
| Sampler identity | agl's `registerSampler` finds a sampler it has registered by a 16-bit hash of the NVNsampler's bytes 8 to 0x60 and `nvnSamplerCompare`, and on a miss takes the next free slot of its table (a cursor that goes round). The NVN layer gives every sampler state one object and writes the state's words after the tag, so equal samplers have equal bytes, as the driver's do. When each `nvnSamplerInitialize` made a new object, nothing matched: some 140 registrations a frame went round the table every ~18 frames and took slots materials still drew with (the environment cube's sampler got a sampler clamped to one mip level of the cube, and the scene lost its ambient light for a few dozen frames at a time). | `SamplerInitialize` (runtime/src/nvn) |
| Textures over the same memory | agl draws the scene colour into a 2D array of one layer and also makes a 2D texture over the same memory. Textures of the same pool, offset, format and size whose targets differ only by a one-layer array share one renderer image (`render_texture`), as they share texels on the console. | `TextureInitialize` (runtime/src/nvn) |

### The console's messages, and what the game does with them

`al::ApplicationMessageReceiver` asks for focus handling mode 3 and for resume, operation and performance notifications, and
`update` takes one `nn::oe` message a frame.

| Message | What the receiver does | What comes of it |
|---|---|---|
| 0x04 exit request | sets +3 | `ProductSequence::update` calls `PlayReport::SaveAndQuit`: telemetry, nothing else |
| 0x0F focus changed | asks `GetCurrentFocusState` and drops the answer | nothing: the game doesn't pause by itself |
| 0x10 resumed | sets +2 | nothing outside the goggles; in them `VRDirector::returnFromSleep` starts the motion sensor again, and a permission withdrawn meanwhile ends the mode |
| 0x1E operation mode | sets +0, reads the mode into +8 | `ProductSequence::update` picks the frame buffer from +8 every step, and writes a report; docked also sets +4 (leave the goggles) |
| 0x1F performance mode | sets +1, reads the mode into +0xc | nothing: `al::getGpuPerformance` and its like have no callers |
| 0x47 | `EndVrMode`, then `BeginVrMode` again, or +4 when docked | the goggles' picture anew |

The runtime sends 0x1E and 0x1F. Pausing at another window is the runtime's own.

### FSR 3 scene inputs

In docked captures of the opening and Pull-Up Stage, the RGB10A2 scene composite runs before UI draws into that same image. The later pass into the RGBA8 window image already sees the HUD.

The runtime captures the view and projection at `al::GraphicsSystemInfo::updateViewGpu`, the main depth buffer allocated by `al::RenderVariables`, and the colour target of `al::HdrCompose::draw`. The NVN bridge records the scene marker after the composite on the command buffer that bound that colour target. With FSR 3 enabled, the renderer jitters the scene viewport before the marker. It builds RG16F camera motion from consecutive view-projection matrices and depth, then estimates residual object motion by matching patches in consecutive scene images.

The temporal upscaler runs at the scene marker. The renderer puts its output back into the game's composite before the HUD and window pass. The optional frame generation pass uses the encoded HUD-free output, the finished game frame with its HUD, depth and motion. The presenter inserts the result between game frames when the frame cap and refresh rate permit. `TOAD_FSR3_TRACE=1` logs the capture dimensions, reads back the centre motion vector periodically, and records frame generation for headless replay when enabled.

### Calls the generated code makes directly

The lifter turns a `bl` to a known function into a direct C++ call, which does not pass through the dispatch table
where an override sits. Of the fifty-two overrides, seven are only ever reached through vtables (`procFrame_`,
`GameSystem::movement`, `ControllerMgr::calc`, the subjective camera's `update`, and the layouts' two `CalculateImpl` and `Draw`) and work by replacing their table
entry. The other forty-five are called directly, among them `kp::getRightStick` (5 call sites), `al::CameraDirector::update` (7),
`al::LiveActorKit::preDrawGraphics` (4), `sead::PerspectiveProjection::set` (2),
`agl::driver::NVNMgr::registerSampler_` (2, both in `registerSampler`), `al::GameFrameworkNx::initAgl` (1),
`sead::GameFrameworkNx::initializeGraphicsSystem` (1), `al::initDrawInfo` (3), `eui::SetupDrawInfoOrtho` (1),
`agl::sdw::ShadowMap::setSize` (1), `sead::GameFrameworkNx::initialize` (1),
`agl::utl::DynamicTextureAllocator::initialize` (1), `al::GraphicsStressDirector::getBufferSizeX` and `getBufferSizeY` (1 each), `al::RenderVariables::RenderVariables` (2), `al::GraphicsSystemInfo::updateViewGpu` (2), `nn::vfx::System::SwapBuffer` (1) and `al::HdrCompose::draw` (1). For those the lifter has to emit
calls to these addresses through `nx::call` (the table), listed in `runtime/game/data/v130_dispatched.txt`.

### What the overrides cost, and add-on content

Read hook by hook, for a frame at the console's settings (60 a second, 16:9, 100 %, everything else off). None goes over a
list that grows with the scene.

| Overrides | Called | With its option off |
|---|---|---|
| `procFrame`, `gameSystemMovement`, `controllerMgrCalc` | once a frame | the settings copied under a lock, the clock read, one step |
| `cameraDirectorUpdate`, `kitPreDrawGraphics` | once a step for each scene | a few numbers kept |
| `perspectiveSet` | once a step for each view | a list of 16 looked through |
| `getRightStick`, `padHoldRightStick`, `brigadeCalcBaseAngle`, `subjectiveUpdate`, `screenFaderUpdate` | a few times a step | a few comparisons |
| `vfxSwapBuffer` | once a step for each scene | a number kept under a lock |
| `modelCafeCalc`, `modelSwapBuffer`, `uniformBlockSwap` | for every model, or block of uniforms | one flag read (`interpolate_models` on: every bone of the model copied) |
| `ui2dLayoutCalculateImpl`, `euiLayoutCalculateImpl`, `ui2dLayoutDraw` | for every layout shown | the width compared (wider than 16:9: all its panes walked) |
| the five `layoutPosFrom...`/`touchLayoutPos`, `layoutDisplayWidth`, `touchEffectShow`, `alInitDrawInfo`, `euiSetupDrawInfoOrtho` | for a place asked for | the width compared |
| `shadowMapSetSize` | once a step | a square root |
| `stressBufferSizeX`, `stressBufferSizeY`, `renderVariablesCtor`, `updateViewGpu`, `hdrComposeDraw` | once a frame for each view | a few comparisons |
| `bloomDraw`, `pfxDofDraw`, `godRayDraw`, `lightStreakDraw`, `edgeDrawerDraw` | once a frame for each view | one number compared |
| `renderBufferCtor`, `textureInitialize`, `gpuMemAlloc`, `vrDrawDistortion` | as the game makes such things | one number compared |
| `registerSampler`, `szsDecode`, `szsStream`, `createWithOption` | no option; loading and drawing | less than the game's own |
| `initAgl`, `initializeGraphicsSystem`, `frameworkInitialize`, `dynamicTextureAllocatorInit`, `vrOffscreen` | once, at the start | nothing in a frame |

The add-on content is data alone: archives in `ObjectData` and `StageData`, read before the game's own of the same name. No
override goes by a file's or a course's name, and the pack has no layouts, so the rules for wide screens meet none they don't
know. What depends on the data has a limit of its own: at most 8 views are drawn between steps, shadows larger than the pool
has room for are made smaller, a layout of another shape than 16:9 is left alone, packed files are unpacked by their
own header as the game does it. Another version of the *program* is what would break an override: there a function
found anywhere but its 1.3.0 place is left alone, with its settings greyed out (section 4).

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

### The layouts on a wide screen

The 96 layouts of the 1.3.0 update that the program names (of 136; the other 40 are parts inside them), read from their
archives. Up to 16:9 (4:3, 16:10, 16:9, a phone held upright) the picture is 16:9 and every layout is the console's. The
rest is for 21:9, 32:9 and a phone held sideways. "Moved" is with `hud = edges` only, "covers" with both.

| Layouts | Anchored | On a wide screen |
|---|---|---|
| `StageSceneLayout` | coins, players, items left (x -594); clock, button hints right (596, 640); two players: `Txt1P`, `Txt2P` and the glow about the screen | moved; the glow's frame covers |
| `FilterAiming` | buttons right (596), the sight's mask 1440 wide | moved; the mask covers, its round hole stays round |
| `CourseSelect`, `SeasonSelect`, `WipeOpening` | the hints at the top left (-504, -437), amiibo right (520) | moved; grounds and dims cover; the curtain comes from the screen's edge |
| `CourseSelectItemDemo`, `StaffRollJob`, `StaffRollName`, `ButtonBack`, `ButtonBackParts`, `TitleLogo` | one side (-474, -530, -640; the words under the title 600) | moved; the title's sky covers in its own shape and goes on mirrored at the sides |
| `AmiiboGuideBoot`, `AmiiboGuideMessage`, `AmiiboHeadCatch` | bars across the screen; `Button` right (500) | the bars cover; the button moved |
| `PauseMenu`, `GuideMessage`, `WipeFilter`, `WindowProcessing`, `WindowPlayModeSelect` | bars, dims and perforations across the screen, the rest in the middle | cover; the rest stays |
| `GuideMessage_Cam`, `Window2PControls` (two players) | a half for each player | each half reaches from the middle to its edge |
| `PauseMenuControlGuide` | pages one screen's width apart | the ground covers, the pages stand a wide screen apart in their own shape |
| `WipeFade*`, `HeadGameOver`, `GameOverMenu`, `CounterPlayerInfo`, `StaffRollFin`, `StaffRollNintendo`, `TitleLogoDemo`, `ButtonPixelToad`, `TouchRotateGuide`, `GuideMessageDRC`, `AmiiboCourseIn`, `AmiiboWindowMessage`, `WindowCameraChange`, `WindowConfirm*`, `WindowMessage`, `WindowSave`, `VR_Calibration`, `VR_Undock` | a dim or a fade over the screen, a window in the middle | cover |
| `WindowBoot` | one drawing, 1280x720 | the same: its own shape, mirrored sky at the sides (up to 1.6 times 16:9; beyond, at 32:9, stretched by the rest) |
| `FilterCourseOpen` | a dim about a page of the book, its hole right of the middle (480) | its frame wider at both sides, the hole as large as it was and at its page |
| `WipeCircle*`, `WipeClear*`, `WipeContinue`, `WipePictureDemo`, `WipeStart`, `WipeMiss` | a round hole, closed 1536 units wide | larger as a whole, so that it covers |
| `TouchEffect`, `TouchEffectP2`, `PlayerIDIcon` (`1P`, `2P`), `GuideBalloon`, `GuideFrameOut`, `PopScoreNumber` | a place in the scene or under the finger | follow it over the whole width ("3D places in the layouts") |
| `CourseBook*`, `CoursePage*`, `CourseInfo*`, `CounterBonus`, `CounterLock`, `CounterWarpCube`, `HeadCourseClear`, `HeadMiss`, `PaintMode`, `GuidePauseParts`, `AmiiboCourseInIcon`, `AmiiboCourseInfoDotDemo` | the middle, the book's two pages either side of it | stay in the middle |
| `VR*`, `VR_GoggleSetup`, `VR_PauseMenu` | other shapes, for the goggles | left alone |

How the pictures on those panes behave (1.3.0): a picture's corners have their places in the texture at `Picture+0xf0` (how many
sets there is room for, how many there are, and at +8 the sets: left and right at the top, then at the bottom), read by
`Picture::Calculate`; what comes past the texture's edge is in the material's memory (`Material+0x18`, 16 bytes a texture; bits
0-1: the edge, the texture again, mirrored), read as it is drawn. A widened picture whose texture repeats (the perforations, 82
to 192 times across) or is a drawing (the sky, the start) has its corners moved apart by as much for the calculation. The dotted
grounds need nothing: their dots are laid by projection (`TexGenSource` 3 and 4 with neither "fit" bit), always of one size. A window's
frame sizes are at `Window+0xda` (left, right, top, bottom), its frames at +0x110; the frame's texture lies from its outer edge.

Still so on a wide screen: at 32:9 the title's drawing is a quarter wider than it was made, since its mirror image would show the
castle twice. (Seen drawn: the castle's mirror image begins at 1.58 times the width. Cutting off top and bottom instead, to keep
the shape, takes the bird's crown and the dragon at the bottom, which leave 3 and 5 percent of the height free.)

## 4. The hook table (1.3.0)

`main`'s segment sizes pick the table (text 0x6c09d0, ro 0x8a5c04). Every site is looked up by its mangled name;
one found anywhere but its 1.3.0 offset is left alone (`option_works` tells the menu which settings then do nothing). There
is no table for another version: the game before the update is 32-bit code, which this port doesn't lift, so there is
nothing here to find or to check a pattern in. `override`: installed by `runtime/game`; `reference`: found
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
| `modelCafeCalc` | Interpolation | override | `main+0x356260` | 348 | `alModelCafe::calc(sead::Matrix34<float> const&, sead::Vector3<float> const&)` |
| `modelSwapBuffer` | Interpolation | override | `main+0x35f430` | 108 | `al::SimpleModelG3D::swapGPUBuffer()` |
| `modelUpdateBuffer` | Interpolation | reference | `main+0x35f4a0` | 240 | `al::SimpleModelG3D::updateGPUBuffer(sead::Matrix34<float> const*)` |
| `uniformBlockSwap` | Interpolation | override | `main+0x3a8e30` | 104 | `al::UniformBlock::swap()` |
| `vfxSwapBuffer` | Interpolation | override | `main+0x504db0` | 88 | `nn::vfx::System::SwapBuffer()` |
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
| `pfxDofDraw` | DepthOfField | override | `main+0x660930` | 984 | `agl::pfx::DepthOfField::draw(agl::DrawContext*, int, agl::RenderBuffer const&, agl::TextureData const&, bool, float, float) const` |
| `pfxDofDrawCompose` | DepthOfField | reference | `main+0x661840` | 1236 | `agl::pfx::DepthOfField::drawCompose_(agl::DrawContext*, agl::pfx::DepthOfField::DrawArg const&) const` |
| `layoutKitDraw` | Layout | reference | `main+0x2f4ba0` | 16 | `al::LayoutKit::draw(char const*) const` |
| `ui2dLayoutDraw` | Layout | override | `main+0x4d7630` | 96 | `nn::ui2d::Layout::Draw(nn::ui2d::DrawInfo&, nn::gfx::CommandBuffer&)` |
| `ui2dCalculateGlobalMatrix` | Layout | reference | `main+0x4d63b0` | 76 | `nn::ui2d::Layout::CalculateGlobalMatrix(nn::ui2d::DrawInfo&, bool)` |
| `layerCalc` | Layout | reference | `main+0x657e60` | 3460 | `agl::lyr::Layer::calc_(sead::Controller const*, int, bool)` |
| `layerGetRenderProjection` | Layout | reference | `main+0x657cc0` | 48 | `agl::lyr::Layer::getRenderProjection() const` |
| `layoutPosFromWorld` | Layout | override | `main+0x391f20` | 140 | `al::calcLayoutPosFromWorldPos(sead::Vector2<float>*, al::IUseCamera const*, sead::Vector3<float> const&, int)` |
| `layoutPosFromWorldClamped` | Layout | override | `main+0x392210` | 200 | `al::calcLayoutPosFromWorldPosWithClampOutRange(sead::Vector3<float>*, al::SceneCameraInfo const*, sead::Vector3<float> const&, float, int)` |
| `layoutPosFromWorldInfo` | Layout | override | `main+0x392ff0` | 148 | `al::calcLayoutPosFromWorldPos(sead::Vector2<float>*, al::SceneCameraInfo const*, sead::Vector3<float> const&, int)` |
| `layoutPosFromWorldInfo3` | Layout | override | `main+0x393090` | 156 | `al::calcLayoutPosFromWorldPos(sead::Vector3<float>*, al::SceneCameraInfo const*, sead::Vector3<float> const&, int)` |
| `touchLayoutPos` | Layout | override | `main+0x3ee820` | 324 | `al::calcTouchLayoutPos(sead::Vector2<float>*)` |
| `layoutDisplayWidth` | Layout | override | `main+0x391570` | 8 | `al::getLayoutDisplayWidth()` |
| `touchEffectShow` | Layout | override | `main+0xe58b0` | 1044 | `TouchEffect::tryShowEffect(sead::Vector2<float>*, int, bool)` |
| `alInitDrawInfo` | Layout | override | `main+0x413b10` | 420 | `al::initDrawInfo(nn::ui2d::DrawInfo*, nn::ui2d::GraphicsResource*, nn::font::Rectangle const&)` |
| `euiSetupDrawInfoOrtho` | Layout | override | `main+0x6a1e60` | 200 | `eui::SetupDrawInfoOrtho(nn::ui2d::DrawInfo*, nn::ui2d::Size const&)` |
| `ui2dLayoutCalculateImpl` | Layout | override | `main+0x4d74e0` | 108 | `nn::ui2d::Layout::CalculateImpl(nn::ui2d::DrawInfo&, bool)` |
| `euiLayoutCalculateImpl` | Layout | override | `main+0x6ab980` | 124 | `eui::LayoutEx::CalculateImpl(nn::ui2d::DrawInfo&, bool)` |
| `edgeDrawerDraw` | Resolution | override | `main+0x373bd0` | 40 | `al::EdgeDrawer::draw(agl::RenderBuffer const*, agl::RenderBuffer const*, agl::TextureData const*, agl::TextureData const*, agl::ShaderMode, int, float, float) const` |
| `godRayDraw` | Resolution | override | `main+0x375e60` | 1748 | `al::GodRayDirector::draw(int, agl::RenderTargetDepth const&, agl::TextureData const&, sead::Matrix34<float> const&, sead::Matrix44<float> const&, agl::ShaderMode, al::SimpleModelEnv const*, al::LiveActorKit*) const` |
| `lightStreakDraw` | Resolution | override | `main+0x37f9b0` | 828 | `al::LightStreakDirector::drawToRenderBuffer(int, agl::RenderBuffer const&, sead::Viewport const&, agl::TextureData const&, agl::ShaderMode) const` |
| `vrOffscreen` | Resolution | override | `main+0x446c00` | 1048 | `VRDirector::initializeOffscreenRender()` |
| `gpuMemAlloc` | Resolution | override | `main+0x5a9390` | 148 | `agl::detail::GPUMemBlockBase::allocBuffer_(unsigned long, sead::Heap*, int, agl::MemoryAttribute)` |
| `renderBufferCtor` | Resolution | override | `main+0x5b2520` | 108 | `agl::RenderBuffer::RenderBuffer(sead::Vector2<float> const&, float, float, float, float)` |
| `textureInitialize` | Resolution | override | `main+0x5bac30` | 220 | `agl::TextureData::initialize_(agl::TextureType, agl::TextureFormat, unsigned int, unsigned int, unsigned int, unsigned int, agl::TextureAttribute, agl::MultiSampleType, bool)` |
| `vrDrawDistortion` | Resolution | override | `main+0x447df0` | 1448 | `VRDirector::drawDistortion(agl::DrawContext*)` |
| `getRightStick` | CameraInput | override | `main+0x27bc00` | 560 | `kp::getRightStick(int)` |
| `cameraInputStickDir` | CameraInput | reference | `main+0x27c620` | 2600 | `kp::tryGetKinopioCameraInputStickDir(GameDataHolder*, sead::Vector2<float>*, int, int, bool, bool, bool)` |
| `brigadeCameraUpdate` | CameraInput | reference | `main+0x1de30` | 980 | `CameraPoserKinopioBrigade::update()` |
| `brigadeCalcBaseAngle` | CameraInput | override | `main+0x1ec10` | 1840 | `CameraPoserKinopioBrigade::calcBaseAngle()` |
| `subjectiveUpdate` | CameraInput | override | `main+0x23690` | 4356 | `CameraPoserSubjective::update()` |
| `padHoldRightStick` | CameraInput | override | `main+0x2782e0` | 224 | `kp::isPadHoldCrossRightStick(int)` |
| `screenFaderUpdate` | FramePacing | override | `main+0x391230` | 52 | `al::ScreenFader::update()` |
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
