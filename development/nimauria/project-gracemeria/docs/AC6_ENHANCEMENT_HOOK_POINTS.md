# AC6 (US, TU0) hook points for upscaling and frame generation

This file lists everything Ace Combat 6 needs to give Xenon before upscaling (FSR/DLSS/XeSS) and frame generation can work for it. For each item it records what the item is, where it is in the executable (`revisions/usa-retail-tu0`, image hash `464905ef5d5a80d8b52697f72f16e8c93c4b81ba`), and where it plugs in.

When that work starts:
1. Fill the **Unknown** rows. The "How to find" column says how for each one.
2. Turn the camera, scene and HUD rows into `revisions/usa-retail-tu0/rendering/rendering.json`. This is Xenon's `xenon.rendering.v1` schema, documented in Xenon `include/xenon/gpu/temporal_profile.hpp`.
3. Add hooks for the remaining rows to `analysis/hooks.json`.
4. Export with `gracemeria-export-analysis`.

Xenon's side is the shared upscaling plan, Xenon `docs/graphics/UPSCALING_FRAME_GENERATION_PLAN.md`.

**Status:**
- **Hooked**: a Gracemeria hook already runs here.
- **Known**: the address or value is verified, but nothing hooks it for this purpose yet.
- **Candidate**: seen in logs, but its meaning is not confirmed.
- **Unknown**: still has to be found.

All addresses are guest addresses in this executable.

## 1. Camera

Upscaling needs the camera for jitter and camera motion. Frame generation needs it for motion and camera-cut detection.

| Item | Status | Value | Plugs into | How to find |
|---|---|---|---|---|
| View-projection matrix: first of 4 vertex-shader float constants, plus row/column layout | **Unknown** | | `rendering.json` `temporal.camera.vertexConstant` and `.layout` | Run with `temporalProbeFrames` in the launch config, during a mission, a cutscene and the hangar. The probe prints candidate constants. |
| Camera world position. AC6 may render camera-relative (large world). | **Unknown** | | `temporal.camera.positionConstant` | Same probe run: a constant whose xyz follows the aircraft. |
| Depth convention: near/far, reversed or not, infinite far plane | **Unknown** | | Xenon `TemporalFrameInputs` depth convention | Read the projection matrix the probe finds. |
| Camera-cut thresholds | Default | 45° | `temporal.cameraCut.degrees` / `.distance` | Tune once cuts are visible in captures. Cutscene cuts should come from section 4 instead. |

## 2. Scene render targets

Upscaling needs the lit scene and its depth at render resolution. Frame generation needs the scene image without the HUD.

| Item | Status | Value | Plugs into | How to find |
|---|---|---|---|---|
| Main scene: 640×360 4× MSAA, resolved as a 1280×720 1× surface over the same EDRAM | **Candidate** | Resolve "render-target format 0 → texture format 6" (8_8_8_8) | `temporal.scene.colorFormats` | Confirm which resolve is the lit scene in a probe frame. |
| Scene depth target, EDRAM base tile | **Candidate** | Log shows `depth base=720 fmt=1` (D24FS8) on a 640×360 full-screen pass | `temporal.scene.depthTile` | Probe frame: the depth bound with the scene colour target. Xenon can also learn it per frame if left empty. |
| Half-resolution effects buffer: smoke and particles, probably | **Candidate** | 640×360 16_16_FLOAT, copied every mission frame to k_16_16_FLOAT | Reactive/transparency mask, or the "post-process" class | Draw log around that resolve: what draws into it, and which pass samples it. |
| Bloom/glare downsample chain | **Candidate** | 128/64/32 px 8_8_8_8 copies every mission frame | Post-process (output resolution, never jittered) | Same. |
| Final composite pass: samples 1280×720 plus two 640×360 textures | **Candidate** | `ps=1DD0A99579500285` | Post-process boundary: where the upscaler output must be by this point | Confirm in a probe frame. |
| Other full-screen 640×360 pass: samples 1280×720 and 160×90 | **Candidate** | `vs=2C85637873D92EAE ps=944225728E6CA260` | Post-process | Same. |
| Front buffer | Known | 1280×720, the swap at `VdSwap` (section 3) | Presentation | — |

## 3. Frame timing and presentation

Frame generation must submit each real frame exactly once, never fire extra guest vblanks, and never advance the game's clocks.

| Item | Status | Address | Notes |
|---|---|---|---|
| `VdSwap` call site: one real frame | Known | return address `0x821F0668` | The real-frame boundary for frame-generation tokens. |
| Present function | Known | `0x821EFCE0` | `r8` "delta" at `0x821EFD64` is how far into the current vblank the swap lands, not game speed. |
| Present timing | **Hooked** | `0x821F05F8` (`ac6PresentTimingHook`) | host-timing-fix |
| Present interval (`r10`) | Known (hook off) | `0x821EFF30` (`ac6PresentIntervalHook`) | Device field `[device+13580]` |
| Flip interval | Known (hook off) | `0x821EEBE4` (`ac6FlipIntervalHook`) | |
| Delta divisor / precision | Known (hooks off) | `0x821EFD38` / `0x821EFD74` | Reference project's high-fps hooks |
| Last vblank time | Known | `[device+16536]` | |
| Frame-rate struct | Known | `0x827BE1F0` | +0 fps, +4 base rate (60), +12 vblanks per frame |
| ApplyFrameRate | **Hooked** | `0x82332138` (`ac6FrameRateHoldHook`) | Holds the front end at 30 |
| SetFrameInterval / SetFrameRate | Known | `0x82332680` / `0x823326A0` | |
| UI animation player, divides by the declared fps | Known | `0x82118CE4` | Must keep the real fps under frame generation |
| GPU interrupt callback | Known | `0x821E63F0` | Guest vblank and interrupt delivery |
| Audio render callback | Known | `0x823B7CE0` | Audio clock: generated frames must not touch it |

## 4. Cutscenes and camera cuts

Cuts must reset upscaler and frame-generation history. Interpolating across a cut blends two different shots.

| Item | Status | Address | Notes |
|---|---|---|---|
| `CAce6DemoManager::Exec` ("DD": briefing, hangar, front-end) | **Hooked** | `0x82184460` (`ac6CutsceneResyncHookDD`) | A cutscene is active while this runs each frame |
| `CX360DemoManagerEM::Exec` ("EM": in-mission story cutscenes) | **Hooked** | `0x821856F8` (`ac6CutsceneResyncHookEM`) | Same |
| EM's caller | Known | `0x82194FB0` | Passes the step `f1` (the frame's measured time) |
| Step timer object | Known | `0x82036DB8`, vtable `0x820634CC` (+28 gives the step), set at `0x823CF020` | |
| **Shot change inside a sequence** | **Unknown** | | Find the sequencer's current-shot index or camera-switch call from the Exec hooks. Then signal it through a new Xenon module service ("reset temporal history"), which doesn't exist yet. `ModuleServicesV1` only has `set_input_context`. |
| Pre-rendered movies: frame generation and upscaling must bypass these | Known (probes only) | PAC decoder: worker dispatch `0x82343E78`, codec dispatch `0x822CF510`, mode-1 entry `0x822CF2F8`, decoder dump `0x821CCC5C` | A "movie playing" flag can come from these |

## 5. HUD and 2D layers

Rendered at output resolution, never jittered, and never interpolated by frame generation. In Xenon's classifier, the first draw using one of these shaders after the scene colour resolve begins the HUD.

| Element | Status | Plugs into | How to find |
|---|---|---|---|
| Flight HUD: speed, altitude, score, time, compass, pitch ladder | **Unknown** shader hashes | `temporal.hud.vertexShaders` / `.pixelShaders` | Probe frame in a mission: the first shaders after the scene resolve |
| Radar / minimap | **Unknown** | Same | Same |
| Target boxes, lock-on, missile reticle, blue hexagon markers | **Unknown** | Same | Same. The hexagons may be target markers or a rendering bug; check first. |
| Kill-cam window ("[DESTROYED]" inset): a second 3D view drawn inside the HUD | **Unknown** | HUD, or a second view (the plan disables temporal features for multi-view frames) | Probe a kill-cam frame |
| Subtitles (cutscenes, radio) | **Unknown** | HUD | Probe a cutscene frame with subtitles |
| Pause menu | **Unknown** | HUD, or bypass | Probe |
| Briefing map overlay | **Unknown** | Whole screen is 2D: bypass the upscaler and frame generation | Probe the briefing |
| Menus and loading screens | **Unknown** state flag | Bypass | Needs a "menu/loading active" signal |

## 6. Gameplay state

Frame generation and high frame rates only apply while flying.

| Item | Status | Address | Notes |
|---|---|---|---|
| Flight-model force step: "flying" heartbeat | Known | `0x823046A0` | Ground variant `0x82305278` |
| Physics accumulator | Known | `0x82329B40` | |
| Path drop | Known (hook off) | `0x82304F40` (`ac6PathDropHook`) | |
| Flight input | **Hooked** | `0x82233208` (`ac6FlightInputHook`) | |
| Menu / loading / pause active | **Unknown** | | Needed to bypass the upscaler and frame generation |

## 7. Moving objects

Motion vectors beyond camera motion. Camera motion alone mis-moves aircraft, missiles and particles.

| Item | Status | Address | Notes |
|---|---|---|---|
| Effect manager, update and draw: smoke, explosions, clouds | **Hooked** (for the effect-mode race fix) | submit `0x821D4A78`, dispatch `0x822B3248`, update `0x822B2E20`, draw `0x820B25D0` (X360) / `0x822B0AD8` (Ace6), mode-1 step `0x822B0848` | Particles: reactive mask or history rejection, not motion vectors |
| Skinned or boned meshes: bone constants | Known (probe) | Xenon `skinning_constants_diag.log` | Previous-frame bones needed for motion |
| Per-object world transforms: aircraft, missiles, ground units | **Unknown** | | Vertex constants per draw; keep the previous frame's per object. Not matchable by shader hash or draw order alone. |

## Scenes to capture when filling this in

One probe run at a playable frame rate, on D3D12 and Vulkan:
- the main menu;
- the opening cutscene, including a shot change;
- the briefing;
- the hangar with its 3D aircraft;
- mission 1: flying, a kill cam, the pause menu, radio subtitles;
- an in-mission cutscene.
