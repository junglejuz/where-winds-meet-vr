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

## The marks on the enemy, not on the HUD panel (0.10.49)

The game places the marks for the head-tracked view, but the HUD panel does not turn with the head: turn the head left
and they slid right ("anti-attached to the headset").

**Telling them apart** (dump trace of 0.10.48, two frames, with and without enemies in view; the trace logs pipeline
state, scissor, stencil, tables and the vertices of every UI draw). The game's UI lists do not separate them (the
frame's first list often holds the whole UI), but the vertices do: UI vertices are 32 bytes - x, y in pixels from the
bottom left, then a float that is 0 for every HUD element (compass, quest marker with its "294 m", chat, menus) and
-1985.0, -1984.0, -1982.4, -1906.4, -1847.4 for the marks: the enemy's distance minus the far distance (2000). Marks
of enemies out of view are drawn too, far outside the picture. The marks are the first draws after the finished scene.

**What the mod does** (`dx12_bridge.cpp`, "world marks"; config `WorldMarks`, panel HUD page):
- In the frame's first list, a draw after the scene whose first vertex has that value stays in the back buffer; the eye
  copies and the redirect to the HUD picture start with the first draw that has not.
- Native: in the right-eye list each mark is drawn through a viewport moved left by `eye distance / distance /
  (tan left + tan right) x width` (`WorldMarks = 2`, default); `1` = no shift (far away), `0` = on the HUD panel.
- A first list with marks but without a HUD draw: the eye copies are taken when it gives the back buffer away or ends.
- Alternate eye / Stereo Rebuild: the game's camera is the drawn eye, so the marks are in its picture where they belong
  (in Stereo Rebuild the rebuilt eye moves them with the scene behind them).
- Vertex and index buffers are noted on every list (`D12HudNoteVb / Ib`); the vertex is read from the game's mapped
  buffer (`D12ViewCpuAt`).

Not known: whether "distance = value + 2000" is exact (the log's `world marks:` line shows the last distance and shift).
The quest and chest markers have the value 0 and stay on the HUD panel.

## 0.10.50: marks in the lists after the first

User's test of 0.10.49: the marks are over the enemies, but with a lock-on the locked enemy's bar and level showed in the
world and on the HUD panel. His dumps (dump02 calm, dump03 locked on):

- Calm: one list holds the scene, all mark draws, then about 120 HUD draws. 0.10.49's rule covers it.
- Busy (lock-on, fight): the game splits the UI over several lists, recorded on other threads. The first list holds the
  scene and 0 to 2 mark draws; the remaining mark draws open the next list, the HUD follows. 0.10.49 sent every list
  after the first to the HUD picture as a whole, so most of the marks landed on the panel (dump03_hud_color shows bar,
  level and three more marks there, dump03_eye_left only one mark box).

Rule now: in a list after the first, the redirect to the HUD picture waits for the first draw that is not a mark. Marks
before it stay in the back buffer (right-eye list: moved viewport as before). If the list had marks, the eye pictures are
taken again at that draw, or at the list's end, so they hold the scene with every mark so far. A later list without marks
takes no pictures: the game's back buffer holds HUD by then. The first list also takes the pictures at its end when it
drew the scene alone (they were stale for that frame before).

Assumption: every mark is drawn before the first HUD element of the frame. A mark-like draw (third vertex float not 0) at
the start of a list that follows HUD draws would put the HUD into the left eye picture. Not seen in three full traces.

The UI trace now runs from the dump over three frame starts, so lists recorded before the first list's barrier are in it.
