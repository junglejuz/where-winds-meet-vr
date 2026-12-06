# Fast AER (RenderMode = FastAER) - 0.10.35, updated 0.10.36

One eye is drawn per game frame (as in AFR); the other eye is rebuilt from that frame's picture and depth, so the
headset gets both eyes new every frame, of the same moment, with this frame's poses. Native stereo is unchanged and
is still the default.

The method is the "AER-infill" stereo reconstruction of GOTGVR 0.7.x (GPL v3; guide `Stereo_Recon_v2.pdf`). This is
an own implementation for this mod, not a port of its 4000-line `recon.cpp`: the shader helpers (depth decode,
sharp sampling, gap search, history placement) follow it; its background memory, matched patches, low-frequency
match, per-eye temporal resolve and all of its HUD separation are not here. This mod did not need the HUD part: the
UI is already its own layer and the frame arrives without it.

## Files

| File | What |
|---|---|
| `src/mod/dx12_depth.cpp` | finds the frame's scene depth in the game's command lists and copies it at Present |
| `src/mod/fast_aer.cpp` | the reconstruction (D3D11 compute on the bridge device), matrices, per-eye history |
| `src/mod/xr_runtime.cpp` | alternate-eye branch of `XrOnPresent`: calls `FastAerReconstruct`, publishes both eyes with this frame's poses |

`g_afr`: 0 native two-pass, 1 AFR, 2 Fast AER.

## Depth (dx12_depth.cpp)

- `CreateDepthStencilView` hook: descriptor -> resource. `OMSetRenderTargets` + the draw hooks: draws per depth target
  per frame. The scene depth = the target of the scene's render size with the most draws.
  Test PC (DLSS performance, 1920x1080 output): 960x540, format 19 (R32G8X24_TYPELESS, i.e. D32F + S8), ~930 draws a
  frame. Other candidates seen: 2048x2048 format 53 (shadow map), 1920x1080 format 20 with 17 draws (something drawn
  after the upscale; not used).
- Its state: every list's last transition of a depth resource is noted while recording and applied when the list is
  EXECUTED (the lists are recorded on 11 threads at once). At Present the scene depth is in state 0x10 (DEPTH_WRITE).
- Copy, on the mod's own list at Present (nothing is added to the game's lists): depth plane -> buffer (footprint
  copy) -> a shared RGBA8 texture that carries the bytes; the shader puts them back together.
- Projection on the test PC: depth = -0.000125 + 0.250031 / distance (reversed Z, near 0.25).

## Reconstruction (fast_aer.cpp)

Matrices come from the frame's per-view constants (`D12FrameView`): camera-relative view-projection, camera axes,
depth mapping. The other eye's view = the drawn eye's moved by the headset's own eye-to-eye transform (`HeadFrame`
poses, x world scale). With `SymmetricFov` the part of the x / y rows along the view axis is the frame's jitter and
is removed for the picture (which is already resolved by TAA / DLSS).

1. **forward** (picture size): each picture pixel gets a distance and is projected into the other eye; the nearest
   one per pixel is kept (`InterlockedMin`, 2 x 2 footprint). The depth is smaller than the picture when an upscaler
   runs, and edges are anti-aliased, so at a depth step a pixel takes the depth of the neighbouring depth cell (3 x 3)
   whose colour is closest to its own; inside a surface 1 / distance is interpolated.
2. **resolve** (picture size): each pixel of the other eye reads the drawn picture where its point shows there
   (5-tap Catmull-Rom). Gaps (nothing landed: behind close objects, the eye's outer strip) and pixels whose source
   place shows something nearer in the drawn picture are taken from that eye's OWN last real frame: placed with its
   own depth in up to 4 steps, accepted within 0.75 px and when not nearer than 0.85 x the gap's background. Where
   that fails the background beside the gap is mirrored in.

History of an eye = its last drawn picture (the copy `XrOnPresent` keeps anyway), that frame's depth and view. It is
used only when that eye was drawn in the call before, within 250 ms, at the same size.

## Measured (test PC, RTX 3080 Ti, 1920x1080 per eye, DLSS performance, null headset, standing still)

| Mode | fps (runs 270 - 274) |
|---|---|
| Native | 47 - 60 (55 in run 274) |
| Fast AER | 67 - 77 (71.5 in run 274, 70 with the head moving) |
| AFR | 72 - 76 |

Rebuilt eye against the same eye drawn one frame later (mean absolute difference, 0 - 255): 1.20 (first version) ->
1.10 / 0.93 (with the colour-guided depth and the "something nearer at the source" test). That figure includes the
frame-to-frame change of the game itself (TAA, wind in the grass).

## What went wrong on the way

- First version (forward pass on the 960x540 depth grid): a second outline ~20 px beside the character's hair
  ornaments and bow, jagged edges. Cause: picture pixels of thin things take the background's depth from the
  half-size depth; moved with the background they land in the gap beside the object and the resolve then copies the
  object's own colour into it. Fixed by 1 (colour-guided depth) and the source test in 2.
- The source test at a 10 % depth step fired on every grass blade (history used over the whole meadow). Now: sure
  cases (the source pixel's own distance is nearer) at 10 %, the doubtful ones only at a 25 % step.

## 0.10.36: seamless edges, DLSS per eye, pass timings (tests 275 - 276)

From the updated guides (`Seamless_Infill_Edges.pdf`, `Upscalers_and_TAA_Fixes.pdf`, `Stereo_Recon_v2_Upgrade.pdf`,
reference GOTGVR 0.7.40 - 0.7.56).

**Seamless-edges pass** (`seamfix` in `fast_aer.cpp`, config `FastAerSeamless`, default 1). Its own compute pass
right after the resolve, same bindings; it leaves at once unless the pixel is
- (a) a narrow hole with the same surface on both sides (the resolve's "crack") where the drawn depth shows something
  15 % nearer at that place (3 taps): the strip a thin object hid. -> the eye's last frame, else the surface's own
  colours from both sides blended across;
- (b) a seen pixel beside a hole (any of 4 sides): the eye's last frame when it shows the same surface (5 %), else the
  same surface a band further away from the hole in the drawn picture (band 1 px; 4 depth cells, at most 5 px, when
  the depth is smaller than the picture);
- (c) a seen pixel the forward pass marked (lowest bit of its key = 0: something clearly nearer beside its source) -
  the 0.10.35 "source test", moved out of the resolve (the guide's rule: never grow the resolve).
Debug tint 1: green = from the last frame, yellow = from a band away. Rebuilt eye against the same eye drawn one frame
later, same scene (test 275): 2.16 / 2.03 with the pass, 2.23 / 2.16 without.

**Upscaler per eye** (config `DlssPerEye`, default 1; AFR and Fast AER). The second DLSS feature the mod already makes
for the right eye is now used on the game's own list when the right eye is drawn, and the motion vectors DLSS reads
are a copy moved to that eye's own previous camera (`MvForEye`, `kMvEyeHlsl` in `dx12_fovdlss.cpp`):
`mv + (uv in the eye's own previous frame - uv in the game's previous frame)`, both from the frame's depth and the
view matrices (`D12ViewRecording` = the view of the lists being recorded; `AerMvMatrices`). The game keeps its real
previous camera. Test PC: vectors are R16G16_FLOAT at render size in uv units (mv scale 960 x 540), DLSS's depth is
R32_FLOAT.
Test 276, head still, sharpness of the drawn eye (mean gradient) / rebuilt-against-drawn difference:

| Mode | drawn eye | difference |
|---|---|---|
| 0 one instance, the game's vectors | sharp | 1.08 - 1.14 |
| 1 instance per eye, vectors moved (default) | sharp | 1.25 - 1.33 |
| 3 instance per eye, correction reversed (test) | blurred, doubled post | 1.41 - 1.50 |
| 2 instance per eye, the game's vectors (test) | blurred | 1.50 - 1.51 |

So the correction has the right sign and size (2 and 3 smear, 1 does not). With the head still, mode 0 and 1 are
equally sharp; that per-eye is better while turning is the guide's claim and is NOT shown by these tests (three
dumps each with a moving fake head gave no clear difference).

**Timings.** GPU timestamps around the passes read forward 0.12 ms, resolve 0.07 ms, seamless edges 0.08 ms - too
small to believe for 2 million pixels; treat them as unproven. Frame rate with the seam pass on / off: 69.2 / 69.8.

Not taken from the guides: the game's TAA off + FXAA (Messiah's TAA switch is not found), jitter per eye, the
frame-generation rules.

## Not done / not known

- Never seen in a headset. Flicker between an eye's drawn and rebuilt frames is the thing to look for.
- Things without depth (alpha-blended hair, particles, glows) move with what is behind them.
- Without DLSS the game's own TAA sees the eyes alternate with one history. Foveated DLSS with Fast AER: not tried.
- Without a scene depth or a view (menus, movies) the frame goes out as plain AFR.
- Other picture formats than R8G8B8A8_UNORM are refused (plain AFR then).

## Config keys (also through live.txt)

`RenderMode = FastAER`; `FastAerSeamless`, `DlssPerEye` (above; also on the panel's Debug page); `FastAerDebug` 1 = tint (orange mirrored background, blue the eye's own last frame, red
nothing found), 2 = the distance map; `FastAerHistory = 0` never use the last frame; `FastAerGapReach` (px at 1920,
default 96); `FastAerDepthTrace = N` logs the depth candidates of N frames. `dump.now` writes two frames in a row
(`eye_left.bmp` / `eye_right.bmp`, then `*_2.bmp`): each eye once drawn and once rebuilt.

## 0.10.38 - 0.10.40: merge with main, the name "Stereo Rebuild", the alternate-eye slowdown

- **Name.** The mode is called "Stereo Rebuild" in the menus (0.10.39). Config: `RenderMode = StereoRebuild`;
  `FastAER` is still accepted. Code and file names keep "Fast AER".
- **Merged from main (0.10.38):** junglejuz's PR #1 (HAGS: follow the off-screen buffers behind the frame-generation
  plugin, `FollowWrapperBuffers`, docs/HAGS.md) and PR #2 (native stereo: right-eye DLSS motion vectors
  `RightEyeMotionFix` 4 / 2 / 0, grass bending map `RightEyeGrassFix`). Both fixes are on the panel's Debug page.
  The right-eye motion pass runs on two-pass frames only (`fovdlss::SetThreadTwoPass`): as merged it would also have
  fired on right-eye frames of the alternate-eye modes. It is not active with foveated DLSS.
  Test 279 (test PC, HAGS off): Native 35.7 fps with the fixes on and off, AFR 71, Stereo Rebuild 67; "d12 wrapper:
  not wrapped"; "grass map: the right eye reuses 2 of 3 256x256 targets".
- **AFR / Stereo Rebuild slow on the user's PC (30 - 37 fps, Native 51, CPU and GPU nearly idle).** Not reproducible
  on the test PC. The user bisected the builds: 0.10.21c fast, 0.10.21d slow. 0.10.21d added `D12SceneScan`
  (dx12_scene.cpp, "which camera draws the scene"). Without the two-pass mode's constant snapshots it read the
  frame's regions (about 2.2 MB) out of write-combined upload memory with ordinary loads, every second frame - the
  stage 4 trap again. 0.10.40: streaming loads (`D12StreamCopy`), every 4th frame unless another camera has the
  scene, and a "scene check cost:" log line (test 280, test PC: 1.6 ms per look; AFR 75 fps with the check on and
  off). The user confirmed 0.10.40 in the headset ("works pretty well").
  Lesson: anything that reads the game's constants at Present must go through the snapshots or streaming loads, in
  every mode - and compare frame rates on the user's PC, the test PC's upload memory reads far faster.
- **HAGS warning (after 0.10.40, next build):** the red banner shows only when HAGS is on and the buffers are not
  followed (90 s after start, or `FollowWrapperBuffers = 0`), and goes away when the follow starts.

## 0.10.41 - 0.10.42: the Native freeze, frame cap for the alternate-eye modes

- **Freeze (picture stops, sound goes on; twice at 60 - 66 % of the world load, once mid-play), user's PC.** 0.10.41
  added the stall report (`stall.cpp`: no Present for 5 / 12 / 30 s -> call stacks of the render thread and of every
  thread inside the mod, as module+offset; symbolize with `llvm-symbolizer --obj=dist/mod/dxgi.dll --relative-address`
  against the build's pdb). It showed a lock-order deadlock: game -> GFSDK Aftermath -> driver (holding the driver's
  lock) -> hooked `ResourceBarrier` -> waits for the mirror's `g_mu`; another thread in `D12MirrorOnClose` held `g_mu`
  and waited inside the driver's `Close`. An old flaw of the two-pass code, not of the merged PRs (the left-eye motion
  copy was suspected first, wrongly). 0.10.42, LOCK RULE in dx12_mirror.cpp: `g_mu` is never held across a D3D12
  call - shadow lists are closed, created and released outside it (`needsClose`, `AcquirePooled`, `CreateShadow`).
- **Panel 110 fps, fpsVR 37 - 46 in AFR / Stereo Rebuild.** The game ran free at 105 - 120 fps with the GPU at 98 %; the
  headset thread got only 45 frames a second through (SteamVR throttled to half rate). 0.10.42: `FrameCap` (default 1,
  panel Debug page) holds the game to the headset's refresh rate in these modes (`framecap.cpp`), and the XR device
  asks for GPU thread priority 7. User's log of 0.10.42: game 90.0 fps, 450 headset frames per 5 s, all with a new
  game frame. Confirmed by the user in the headset ("works well").
- 0.10.41 also: no left-eye motion copy with foveated DLSS (unused there).
