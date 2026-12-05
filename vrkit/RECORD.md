# vrkit recorder — a debug capture of what the headset shows

**Purpose: a reproduction for the developer, not a video for the public.** One button records what the headset
shows (both eyes side by side, at the headset rate, **after** everything the mod does: DLSS / FSR, per-eye
history, sharpening, mod reprojection) for 30 seconds *while the mod logs at full detail*, and puts everything
that explains the picture into one folder the user sends:

```
recordings\capture_YYYYMMDD_HHMMSS\
    rec_<time>.mp4      the video
    rec_<time>.csv      one row per headset frame: poses, FOVs, game frame, new vs repeated, pad
    rec_<time>.json     mod, version, codec, size, a copy of config.txt
    + whatever the mod adds in its onCapture hook: the log of exactly that time, full-quality eye / HUD
      pictures, a dump of the frame's constants, the effective settings (WWM: wwmvr_capture.log,
      dumpNN_*.bmp, rings.bin, config.txt)
```

Then the user's head motion can be replayed on the test PC from the `.csv` (`DebugPoseReplay`).

**The user's side (menu page "Debug", always the last page):**

| Row | Does |
|---|---|
| Record video [Run] — Ctrl+F12 | panel closes, `RecordCaptureSec` seconds are recorded with full logging, the mod adds its files, the panel reopens ("saved: capture_…" in the status line) |
| Video length | 30 / 60 / 90 / 120 seconds, default 30 — the only option |
| Stop the recording now | only while recording |
| Save the last 30 seconds [Run] — Ctrl+F11 | instant replay into `capture_<time>_replay\` (normal logging; the mod still adds pictures / dumps / log tail) |
| Open the log folder and quit the game [Run] | Explorer on the mod's folder, game ended at once |

No codec / bitrate / size options in the menu (config keys exist). Defaults: H.264, 40 Mbit/s, eye height 1600.

Not in the video, by design: SteamVR's own reprojection and the lens distortion (both happen after the mod
hands the frame over). The HUD / menu quads are only in it if the host passes them as overlays (`RecordHud`).

Status: v1 (2026-11-28). Tested with `tools/record_test.exe` on the test PC (RTX 3080 Ti, NVENC):
D3D11 and D3D12 front-ends, HEVC and H.264, 3040x1600 at 89.8-90.0 fps in the files, submit cost on the
caller's thread 0.13-0.5 ms average, stereo halves and HUD overlay checked in a decoded frame, .csv rows =
headset frames. Skips only while the encoder starts (~0.3 s). In a game: Where Winds Meet 0.9.19 (2026-11-28, tests 131-135): H.264 2592x1080 at the headset rate, 3 of
11783 frames skipped, submit 0.1 ms per headset frame, game fps unchanged, pose replay reproduces the recorded
motion. Three bugs found there and fixed (v1.1): the size now follows the eye size when not recording; a
skipped frame no longer uses up the encoder's input request (the encoder stalled for good after a restart);
encoder event callbacks carry their own generator. v1.2 (WWM 0.9.20, tests 136-141): debug capture (timed
recording into its own folder + onCapture hook), the short "Debug" page, "Open the log folder and quit".
Integration to copy: WWM's xr_runtime.cpp (Init, SubmitOneFrame, ApplyPoseReplay) and menu_options.cpp
(CaptureHook, CaptureOnPresent, page "Debug" registered last).

## Files

```
vrkit_record.h            public API (no graphics-API headers needed)
vrkit_record.cpp          core: private D3D11 device, RGB -> NV12, Media Foundation hardware encoder,
                          instant-replay ring, MP4 writer, .csv / .json, hotkeys, trigger files, pad combo
vrkit_record_internal.h   core <-> front-end interface (slots + shared fence)
vrkit_record_shader.h     compute shader shared by all front-ends (scale both eyes, overlays, sRGB)
vrkit_record_d3d11.cpp    D3D11 front-end  (also xrbridge's host for D3D9 / 32-bit games)
vrkit_record_d3d12.cpp    D3D12 front-end
vrkit_record_menu.cpp     the "Debug" page for the vrkit menu (needs vrkit_options, vrkit_menu_core, shell32)
vrkit_pose_replay.h/.cpp  replays a .csv's head motion + pad (DebugPoseReplay)
tools/record_test.cpp     standalone test (no game, no headset)
```

Link: `d3d11.lib dxgi.lib d3dcompiler.lib mfplat.lib mfuuid.lib mfreadwrite.lib ole32.lib oleaut32.lib shell32.lib`
(+ `d3d12.lib` with the D3D12 front-end). Compile only the front-end(s) the mod uses. Windows 10 1703 or later
(shared fences). Nothing to install: the encoder is the GPU's own (NVENC on both PCs) through Windows.

## How it works

```
caller's GPU queue (XR thread)                 recorder's own D3D11 device (same GPU)      encoder thread
-------------------------------                ---------------------------------------     --------------
eye L, eye R (+ HUD / menu)                                                                  
  | compute shader: scale, side by side,
  | sRGB encode, overlays
  v
slot texture (RGBA8, shared NT handle) --fence--> video processor RGB -> NV12 (BT.709) --> MF hardware H.264/HEVC
                                                                                              |  compressed samples
                                                                     replay ring (RAM) <------+------> MP4 writer (own thread)
```

* **Never waits.** Four slots; if the encoder is behind, the frame is skipped in the video and its `.csv`
  row says `encoded = 0`. No CPU readback anywhere.
* **Size.** Each eye is scaled to `RecordEyeHeight` (default 1600, never upscaled), aspect kept, rounded to
  multiples of 8. Limits: H.264 4096 wide, HEVC 8192: full 4776x4112 eyes side by side don't fit either.
  When the eye size changes (window resized, render scale) and stays changed for 0.7 s, the encoder restarts
  at the new size and the instant replay starts over; during a recording the size stays (stretched, logged).
* **Timing.** Sample time = the frame's predicted display time, so the video plays at the real headset
  timing, repeated / reprojected frames included (they are what the user saw).
* **Instant replay** (default on, `RecordReplaySec = 30`): the last 30 s of compressed samples stay in RAM
  (~100 MB at 25 Mbit/s), cut at keyframes (one per `RecordKeyframeSec`). *Save* muxes them into an MP4
  without re-encoding. Main use: the user sees the artifact, then presses Ctrl+F11.
* **Start / stop** writes continuously from the next keyframe (forced at Start).
* Encoder: low-latency mode, no B-frames, peak-constrained VBR at `RecordBitrateMbps`. HEVC falls back to
  H.264 (and back) if one is missing.

## Controls

| Action | How |
|---|---|
| Debug capture (record N s) / end it early | **Ctrl+F12**, menu, `capture.start` file, `Capture()` |
| Capture the instant replay | **Ctrl+F11**, menu, `capture.replay` file, `RecordPadCombo` held, `CaptureReplay()` |
| Plain recording without the capture extras (scripts) | `record.start` / `record.stop` / `record.toggle` / `replay.save` files, `Start()` / `Stop()` / `SaveReplay()` |

Trigger files are polled every 250 ms in the trigger folder (default: the mod DLL's folder, same place as
`dump.now`) and deleted when seen — for scripts: `New-Item "$modDir\capture.start"`.

Captures go to `RecordFolder\capture_<time>\` (default `<mod DLL folder>\recordings\`); plain recordings to
`RecordFolder` itself. H.264 plays everywhere; HEVC (`RecordCodec = hevc`) needs VLC / mpv.

## Config keys

```
RecordEnable = 1          # master switch
RecordCaptureSec = 30     # length of a debug capture (menu: 30 / 60 / 90 / 120)
RecordReplaySec = 30      # 0 = no instant replay (the encoder only runs while recording)
RecordHud = 0             # 1 = the host draws the HUD / menu quads into the video (approximately)
RecordCodec = h264        # h264 | hevc
RecordEyeHeight = 1600    # per-eye height in the video
RecordBitrateMbps = 40    # high enough that shadow / texture detail survives
RecordKeyframeSec = 1
RecordFps = 90            # nominal rate for the encoder; timestamps are the real display times
RecordFolder =            # default <mod folder>\recordings
RecordHotkeys = 1         # Ctrl+F12 / Ctrl+F11
RecordPadCombo = 0        # XInput mask held RecordPadComboMs -> capture the replay, e.g. 0x0320 = Back+LB+RB
RecordPadComboMs = 700
DebugPoseReplay =         # (test PC) path of a recording's .csv: head motion comes from the file
```

Only the first four belong in a mod's config template. A mod may fix codec / bitrate / height in code (WWM does).

Feed them through `record::ApplyConfigKey(settings, key, value)` from the mod's config parser (returns
true if the key was the recorder's), and add them with comments to the config template.

## Integrating into a mod (D3D11, xr_runtime.cpp style)

1. **Init** once at start-up (after the config is read):
   ```cpp
   vrkit::record::Settings rs = g_recordSettings;     // filled by ApplyConfigKey
   rs.modName = "WWM VR"; rs.modVersion = MOD_VERSION;
   rs.configPath = modDir + L"config.txt";
   rs.log = [](const char* m) { LOGI("%s", m); };
   rs.onCapture = &CaptureHook;                       // see "The capture hook" below
   vrkit::record::Init(rs);
   ```
   and `vrkit::record::RegisterMenuPage("Debug", logFolder, beforeQuit);` as the LAST page, before
   `menu::Init` (vrkit_record_menu.cpp; `logFolder` adds the "Open the log folder and quit the game" row), and
   `record::StatusText()` in the menu status line.
2. **Eye swapchain usage**: add `XR_SWAPCHAIN_USAGE_SAMPLED_BIT` to the eye swapchain's `usageFlags`.
   (Without it each eye is copied first: works, costs more.)
3. **Per headset frame** in `SubmitOneFrame`, after the image is in the swapchain image (after the
   `CopyResource` / reprojection draw) and **before `xrReleaseSwapchainImage`**:
   ```cpp
   if (vrkit::record::Wanted()) {
       vrkit::record::FrameInfo fi;
       fi.displayTimeNs = fs.predictedDisplayTime;
       fi.gameFrame = meta.seq; fi.newGameFrame = meta.seq != lastSeq; fi.reprojected = useMod;
       fi.head = ToRec(curPose or meta.hf.pose); fi.rendered = ToRec(meta.hf.pose);
       for (int e = 0; e < 2; ++e) { fi.eye[e] = ToRec(pv[e].pose); fi.fov[e] = ToRec(pv[e].fov); }
       vrkit::record::EyeD3D11 L{g_images[idx].texture, {0, 0, ew, h}}, R{g_images[idx].texture, {ew, 0, ew, h}};
       vrkit::record::SubmitEyesD3D11(g_xrContext, L, R, fi, overlays, nOverlays);
   }
   ```
   (`ToRec`: XrPosef / XrFovf have the same layout as `record::Pose` / `record::Fov` — a memcpy or
   reinterpret_cast is fine.) Fill the poses before calling, i.e. compute the layer poses first. For mono /
   theatre frames pass the same image for both eyes.
4. **HUD / menu in the video** (`RecordHud = 1`): for each visible quad layer, fill an `OverlayD3D11` with
   its texture and `where.r[e]` / `where.eye[e]` from `QuadToEyeRect(quadPose, w, h, eyePose, fov, r)`
   (quad pose and eye pose in the same space; for a view-space quad, transform it by the head pose first).
   Up to two overlays. Approximate (bounding box, no perspective skew), good enough to see what was shown.
5. **Shutdown**: `record::Shutdown()` (finishes the MP4s) then `ShutdownD3D11()` before the device goes.

### The capture hook (what makes the video useful)

`Settings.onCapture(phase, folder, fromReplay)` runs on the recorder's control thread — set flags there, do
graphics work on the render thread.

* **phase 0** (not for replay captures): log a banner with mod version, headset (name, refresh, per-eye size),
  game window size, every setting that matters *including live test switches*; then raise logging: verbose on,
  statistics every second, one line per presented frame carrying the frame number that is `game_frame` in the
  `.csv`. Remember where the log is now.
* **phase 1**: logging back to normal. On the render thread: write full-quality pictures of both eyes and the
  HUD and one frame of the data the stereo patch works on (constants / matrices) into `folder`; copy the log
  from the banner on into `folder` (replay capture: the last few hundred KB), copy config.txt; then
  `menu::core::SetOpen(true)` — the reopened panel is the user's "done".

Dumps hitch the frame: take them at the end, never during the video. Reference: WWM `menu_options.cpp`
(`CaptureHook`, `CaptureOnPresent`). Ask "what would I want next to this video?" and add it.

### D3D12

Same, with `SubmitEyesD3D12(queue, L, R, fi)`: `EyeD3D12{resource, rect, arraySlice, state}`; `state` is the
image's current state (OpenXR colour swapchain images: `D3D12_RESOURCE_STATE_RENDER_TARGET`), it is put
back afterwards. Call it after the mod's own commands for that image were submitted to the same queue
(the one given to OpenXR) and before `xrReleaseSwapchainImage`. Images whose swapchain uses one texture
array for both eyes: same resource, `arraySlice` 0 / 1. `ShutdownD3D12()` before the D3D12 device goes.

### D3D9 / 32-bit (xrbridge)

The xrbridge host submits on D3D11: integrate there with `SubmitEyesD3D11`, exactly like step 3.

### Writing a front-end (Vulkan, later)

A front-end only has to put a side-by-side RGBA8 image into a slot that the recorder's D3D11 device can open,
and signal a fence the recorder can wait on (see `vrkit_record_internal.h`):
1. `detail::Ensure(luid, eyeW, eyeH, "vulkan", W, H, gen)` → size; re-create slots when `gen` changes.
2. Slots: create the image in Vulkan with `VK_KHR_external_memory_win32`
   (`VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT` / OPAQUE_WIN32), or create it on the recorder device
   (`detail::Device()`, `D3D11_RESOURCE_MISC_SHARED_NTHANDLE`) and import it in Vulkan; set `slot.recTex`.
3. Fence: a D3D11 shared fence (`ID3D11Device5::CreateFence(SHARED)`) imported as a Vulkan timeline semaphore
   (`VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT`), signalled after the dispatch.
4. Per frame: `TryAcquire` → dispatch the same shader (compile `vrkit_record_shader.h` to SPIR-V with dxc) →
   signal → `Queue(slot, recorderSideFence, value, fi)`; `NoteSkipped(fi)` when no slot is free.

## Pose replay (test PC)

`DebugPoseReplay = D:\...\rec_20261128_201500.csv` → the mod drives head tracking from the file instead of
the null headset's static pose, synced by display time, looping. In the mod's head-pose code (where
`ApplyFakeHead` runs, i.e. after every `xrLocateViews`):

```cpp
static vrkit::PoseReplay g_pr;  static bool tried = false;
if (!tried && !cfg.debugPoseReplay.empty()) { tried = true; if (g_pr.Load(cfg.debugPoseReplay)) LOGI("pose replay: %zu rows", g_pr.Rows()); }
vrkit::PoseReplay::Sample s;
vrkit::record::Pose live = ToRec(views[0].pose);
if (g_pr.Loaded() && g_pr.At(displayTime, s, &live)) {
    for (int e = 0; e < 2; ++e) views[e].pose = ToXr(s.eye[e]);   // and views[e].fov = ToXr(s.fov[e]) to use THEIR FOV too
}
```

Poses are relative by default: the user's motion, re-anchored on the test PC's start pose (yaw + position).
`s.pad` is the recorded pad state for that moment: feed it into the mod's fake-pad path (`DebugFakePad`) to
replay their input too. Use the same function everywhere poses are read (render pose AND display pose),
otherwise the replay itself causes judder.

## Testing without a game

`tools/record_test.exe <d3d11|d3d12> <hevc|h264> <outfolder>`: draws two animated eyes at 90 Hz for 11 s
(3 s buffering, 5 s recording, then save replay), then opens each MP4 and prints frame count, duration and
fps, and (H.264) decodes a frame to a BMP and prints each half's mean colour (left must be blue-ish, right
red-ish = stereo intact). Build: `tools/build_record_test.sh` (container). The last build and its logs are in
`tools/record_test/`.
The log line at Stop lists why frames were skipped (no free slot / front-end busy / queue full / encoder busy).

Checks for an in-game test: MP4 plays; both halves differ; video fps ≈ headset fps; `.csv` rows ≈ duration × 90;
`encoded = 0` rows rare; GPU time per frame (a few hundred µs) in the mod's stats.
