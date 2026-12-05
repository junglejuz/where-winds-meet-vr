# Fast AER (RenderMode = FastAER) - 0.10.35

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

## Not done / not known

- Never seen in a headset. Flicker between an eye's drawn and rebuilt frames is the thing to look for.
- Things without depth (alpha-blended hair, particles, glows) move with what is behind them.
- The game's TAA / DLSS sees the eyes alternate (one shared history, the game's own motion vectors - a consistent
  pair). Foveated DLSS keeps a per-eye centre history with the shared previous camera: not consistent, not looked at.
- Without a scene depth or a view (menus, movies) the frame goes out as plain AFR.
- Other picture formats than R8G8B8A8_UNORM are refused (plain AFR then).

## Config keys (also through live.txt)

`RenderMode = FastAER`; `FastAerDebug` 1 = tint (orange mirrored background, blue the eye's own last frame, red
nothing found), 2 = the distance map; `FastAerHistory = 0` never use the last frame; `FastAerGapReach` (px at 1920,
default 96); `FastAerDepthTrace = N` logs the depth candidates of N frames. `dump.now` writes two frames in a row
(`eye_left.bmp` / `eye_right.bmp`, then `*_2.bmp`): each eye once drawn and once rebuilt.
