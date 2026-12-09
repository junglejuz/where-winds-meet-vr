# Enemy level marks and health bars missing in VR (0.10.43 - 0.10.48)

**Symptom (user, 2026-12-09).** The red level marks and health bars over enemies show on the flat screen but neither in
the eye pictures nor on the HUD panel. They are there right after loading into VR and are gone for the session after
the first bow aim, wind sense (R3) or crouch (L3). Fights cannot be staged on the test PC: found by builds with live
test switches that the user stepped through in the headset.

**Cause.** In head-tracked modes the mod gives the game's main ("culling") camera the headset's frustum every frame
(`wwm_camera.cpp`, `hk_SetTransform`; culling, fog and foliage need it). Until 0.10.47 that call also passed the
PROJECTION camera's picture size - the DLSS input size (2473x2055 for a 4946x4110 window). The game reads this camera
back: every frame it asks for the camera's own vertical angle with the window's shape, and on a zoom / crouch its call
passed the size the mod had left there. From then on the game did not draw the marks any more (the monitor picture in
the dump had none; chest and quest markers were not affected).

**Fix (0.10.48).** `CameraKeepSize = 1` (default): the culling camera gets the headset's angles and the projection
camera's near / far, but keeps its own picture size. `CameraKeepSize = 0` is the old behaviour.

**What the tests showed, in order**
| Build | Finding |
|---|---|
| 0.10.43 | Monitor picture in the dump (`dumpNN_monitor.bmp`), UI draw trace. Every UI draw is mirrored into the HUD picture (0 left out); the marks are missing in the GAME's picture in VR. The depth-stencil of the redirected UI is not the cause. |
| 0.10.44 | `MarkTest` 1 (culling camera keeps the game's frustum) and 3 (game keeps its own FOV everywhere) bring the marks back; 2 (no position field) does not. |
| 0.10.45 | Giving the frustum back at the game's gamepad read / window question: never on the camera's thread. After the projection camera's BuildProjection: 0.07 ms after the mod's write = same as 1 (scenery and shadows culled with the game's narrow view: "white at the edges"). |
| 0.10.46 | Entry hooks made at run time (register-preserving stub, function start from the unwind data) on `wwm.exe+0xa849c0` (sets a camera's projection; called twice a frame: main camera ~4 ms before SetTransform, projection camera right after it). Logs: the game asks `47.797 47.797 42.5 42.5 @ 4946x4110` every frame (camera's own vertical angle x window shape), and `26.495 26.495 22.5 22.5 @ 2473x2055` on a zoom (the mod's size read back). |
| 0.10.47 | `MarkTest` 14 (keep the camera's own size) and 15 (and its near / far): marks stay through zoom, crouch, wind sense; no white edges, no fog slabs (user). |

Game addresses seen (this game build): `PerspectiveCamera` projection wrapper `+0xa849c0` (call sites `+0xa84ac4`,
`+0xa84ca3`, `+0xa84b78`, `+0xa84bf8`), per-frame caller around `+0x4fe5a7 .. +0x4fe698` (from `+0x4fd2ab`), event
caller `+0x782ed0` (from `+0x4fa725`).

**Still open: the marks sit on the HUD panel.** The game places them for the head-tracked view, but the panel does not
turn with the head: turn the head left and they slide right. They belong into the eye pictures (left eye as the game
draws them, right eye shifted by the enemy's distance). The game's UI lists do not separate them from the HUD (the
frame's first list sometimes holds the whole UI), so the draws have to be told apart: 0.10.48's dump trace logs, for
every UI draw, pipeline state, root signature, scissor, stencil, descriptor tables and where its vertices are.
