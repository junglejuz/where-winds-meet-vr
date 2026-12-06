# HAGS (hardware-accelerated GPU scheduling) - open problem

## What happens

With HAGS **on** in Windows, a tester (0.10.3x, DLSS on, frame generation switched off in the game) saw:

1. The HUD and the game's menus were not on the mod's panel: they were drawn into the eye image, out of bounds,
   and moved with the head.
2. Weak / wrong stereo: the right eye showed the left eye's picture.

With HAGS **off** on the same PC, same settings, everything worked (also with DLAA and DLSS 5).
The developer's PCs have HAGS off, so this has never been reproduced there.

## What the log showed

- With HAGS on, the game keeps Streamline's frame-generation plugin loaded (`sl.dlss_g.dll`), even with frame
  generation off in the options. Without HAGS the plugin is not loaded (DLSS frame generation requires HAGS).
- The swap chain the mod then sees has **6 buffers and flags 0x840** instead of the normal one.
- `wwmvr.log`: the statistics line `d12 hud: ...` reports **0 back-buffer binds**. The mod never sees the game
  bind a back buffer as a render target.

## Why that breaks the mod (working theory - not verified)

The DX12 path finds the frame's structure through the back buffer:

- `dx12_bridge.cpp` keeps the swap chain's buffers in `g_bbs` (filled with `IDXGISwapChain3::GetBuffer`).
- `D12HudOnBarrier`: a command list that takes a back buffer out of `PRESENT` is the frame's "opener" (finished
  scene, then UI).
- `D12HudOnSetRT`: a bind of a back buffer is where the UI split happens (scene copy before the first UI draw, UI
  redirected into the HUD layer). `s_bbBinds` counts these.
- The right eye's pass and the eye copies hang on the same events.

With the frame-generation plugin loaded, Streamline hands the game a **proxy swap chain**: the game draws into
Streamline's own buffers, and Streamline copies/presents to the real swap chain. The resources the game binds are
then not the ones in `g_bbs`, so nothing matches: no opener, no UI split, no right-eye pass - the mod falls back to
showing the left picture in both eyes with the UI baked in.

Things to find out first:
- Which swap chain does the mod hook: the game-facing proxy or the real one underneath (the mod is `dxgi.dll`, so
  it sits below Streamline's interposer)? What does `GetBuffer` on each return?
- Which resource does the game transition out of `PRESENT` and bind for the UI in that mode? (Log every
  PRESENT -> RENDER_TARGET barrier and every single-RT bind with size and format; `dx12_probe.cpp` has the hooks.)
- Is the present then done by Streamline on a different queue / thread, and does the mod's Present hook still fire
  once per game frame?

## Possible fixes

1. Recognise the proxy's buffers as back buffers (by the barrier out of `PRESENT` with back-buffer size/format, or
   by hooking the proxy's `GetBuffer`) and add them to `g_bbs`.
2. Keep the frame-generation plugin from loading (the game does not use it with frame generation off).
3. Keep what exists today: the mod detects HAGS (`hags.cpp`, `HagsState()`) and shows a red banner on the first
   page of the panel telling the user to switch it off.

## Testing without HAGS hardware state

`DebugHags = 1` in `config.txt` forces the banner only. To reproduce the fault itself HAGS must be on
(Settings > System > Display > Graphics > Default graphics settings, reboot) on an RTX card.

---

# Fix: follow the buffers the game really draws into (`FollowWrapperBuffers`, default on)

Measured with HAGS on (RTX 4070 Ti, Virtual Desktop, DLSS on, frame generation off in the game): the game keeps NVIDIA's
frame-generation plugin (`sl.dlss_g`) loaded, draws its frame into the plugin's own textures, and the plugin COPIES the
finished picture into the real back buffer just before Present, on another queue. The real back buffers are then never
a render target, so the UI split, the right-eye pass and the eye copies never found the frame.

What the mod does now (`dx12_bridge.cpp`, "Off-screen wrapper"):
- **The game's buffers** = whatever is copied (same size, 2D) into a real back buffer. They are used in place of the real
  ones while the real ones get no render-target use at all ("wrapped"); it stays so until the real buffers are drawn into
  again, so loading screens without copies don't flip it. No module names, no calls into Streamline.
- **The game's queue** = the queue that executes the list opening such a buffer (PRESENT -> RENDER_TARGET). The frame's
  lists are collected there, and the mod's copies run there; the swap chain's own queue is kept separately.
- **This frame's picture** = the followed buffer opened by the last executed opener list.
- **Order across queues:** after each submit on the swap chain's queue the mod signals its own fence; the game's queue waits
  for it on the GPU (no CPU wait) before the mod's first copy of the frame, so the right-eye pass never overwrites the
  texture while the plugin is still copying it.
- **Crash guards:** on a queue switch the collected frame is dropped (replaying the plugin's copy list on the game's queue
  removed the device once), and a frame whose lists ran on another queue is never replayed.

Without a wrapper nothing is copied into the real buffers, so nothing changes (HAGS off behaves as before).
`FollowWrapperBuffers = 0` (also live through live.txt) restores the old behaviour. Log lines: `d12 wrapper: ... is copied
into the real back buffer`, `the game draws OFF-SCREEN behind a wrapper - following its buffers`, `d12: the game's frame
queue is now ...`, and a `d12 wrapper:` status line every 5 s.

Tested with HAGS on: depth and the HUD on the panel are back; with the switch off the symptom returns (no depth, HUD on the
face); 6 off/on switches (12 queue switches) without a crash; DLSS on and off both work. Not changed here: with DLSS on, the
right eye can smear while the camera turns (its DLSS motion vectors are built against the previous left-eye camera) - a
separate issue; from the code path it should not depend on HAGS, but that was not measured with HAGS off.
