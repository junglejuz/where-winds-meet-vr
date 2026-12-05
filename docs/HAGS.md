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
