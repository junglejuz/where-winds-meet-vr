# WWM DX12 stage 8 — 0.10.21 (a–d): character creator, movie screen, flat toggle

Date 2026-12-02. Builds on the PC: `builds\dx12_test_0.10.21a/b/c/d` (d = current; not yet promoted to `builds\dx12_native_stereo_hud`, which is 0.10.20). Version string `0.10.21d-dx12`.

## What changed
- **Creator skin missing in the right eye (a, confirmed in headset).** `ShadowTarget` treated the creator's 3840x3191 scene depth as a shadow map and skipped it in the right-eye pass. Now a depth target counts as a shadow target only when it is square or both sides are powers of two.
- **Intro movie on an oversized screen (a, confirmed).** In `xr_runtime.cpp` fallback, DX12 Native/AER frames without a stereo pair go to the flat quad (`mono = false`, 750 ms hold) instead of the head-locked mono path.
- **L3 + LT gamepad combo (c, confirmed "did its job").** Held 300 ms, not with R3, not while the panel has the input: toggles Flat <-> the previous 3D mode. Not saved. Config `FlatToggleCombo`. `menu_options.cpp`, `vrkit::input::LastPad`.
- **Creator customisation pages head-locked in 3D (d; verified on the test PC, tests 253–257; headset confirmation pending).**
  - Cause: these pages are a scene of their own. The character stands at the world origin and is filmed by a SECOND full-size camera at about (-0.07, 1.70, 4.17), long lens (VP x/y scale 9.49 / 11.43, about 12 degrees). The world camera (347.5, 40.3, -160.5 in the creator), the one `g_mainT` tracks, keeps getting SetTransform and draws next to nothing. d12const dumps: ~390 VP matrices of the portrait camera against 20–120 of the world camera; identical at head yaw -15 / +15.
  - Wrong theory (b): "scene attached to the camera", detected from object w-rows not changing while the head turns. It only looked at matrices of the tracked camera, which do turn. Removed.
  - Fix: `dx12_scene.cpp` `D12SceneScan()` at Present (every 2nd frame, all modes, also while flat). Finds every VP-form group in the frame's constants (z row without direction and w in (1e-4, 1], unit w row at right angles to x and y rows, UI projection excluded), buckets by direction, solves the camera position from rows 0/1/3. Camera within 4 m of the tracked camera's game position (`HeadGameCamera`) = main. Rule: largest other camera >= 60 matrices and >= 2x main (to enter); >= 30 and 2x other >= main (to stay). Score +1/-1, enter at 8, leave at 0. While set, `HeadApplyTransform` returns false like the title AND clears the head records (a static camera otherwise matched old records by position for ever: test 255 stayed in stale 3D).
  - Config / panel: `CameraLockedFlat` ("Flat screen for portrait scenes"), default on.
  - Open-world figures for comparison (test 239 dumps): main 457, largest other 66.
- **Main camera choice (`wwm_camera.cpp`).** Was: camera with the most SetTransform calls since start. The portrait camera would have overtaken after a long creator session and the world would have had no head tracking for as long again. Now: the main camera stays while the game keeps setting it; another takes over after 120 qualifying calls without one on the main.

## 0.10.21e (2026-12-02 evening) after the headset test of d
- User's log of d: the creator went flat, but (1) in the cutscenes after it the detector switched flat <-> 3D 25 times in 4 minutes (seen as flashing), (2) in the creator there were bursts of 3D while its camera moved.
- (1) Cause: in cutscenes the VP matrices are written relative to a point near the camera, so the position solved from a matrix is not the world position; every close-up counted as "another camera". Fix: per-view blocks decide (`D12ViewMainBlock`: direction rows 3, camera position row 18, size). A direction is "main" if a block with that direction sits within 4 m of the tracked camera (or the matrix position does); it is "other" only if a block with that direction and at least half the largest block area sits elsewhere.
- (2) Cause: `StereoD12Begin` accepted the portrait camera's block with a HELD head record. Fix: no right-eye pass while `D12SceneOtherCamera()`.
- Tested: world only (test 258: 0 false frames, head tracking normal). Creator and cutscenes can no longer be reached on the shared account (character finished). Offline check: the creator dumps of test 254 contain the confirming full-size block.
- Also seen once: whole-game freeze in a cutscene with 21c (render thread stops logging at 22:17:13, XR thread continues). Cause unknown.

## 0.10.22 (2026-12-02 late): one-file install, VR by default
- Defaults changed on the user's decision: RenderMode Native (was Flat), RenderResolution Auto (was Game), HorizonLock false (was true); struct defaults in `config.h` and the template in `config.cpp`.
- First-start bug found by test 259: when config.txt was missing, `LoadConfigPath` wrote the template and returned without reading it, so `activeMode` stayed Flat whatever the defaults said. Now it reads the file it just wrote.
- Test 260 (0.10.22, loader DLL packed inside dxgi.dll and written to the mod folder at start): worked, but replaced the same evening by:

## 0.10.23: OpenXR loader linked statically
- The toolchain's `openxr_loader.lib` is only an import library. The loader is compiled from the Khronos sources in `$DEPS/OpenXR-SDK` (release 1.1.65): `src/loader/*.cpp` (without android_utilities), `src/common/filesystem_utils.cpp`, `object_info.cpp`, the three jsoncpp files and `src/xr_generated_dispatch_table_core.c`, objects in `build/xrloader`, linked into dxgi.dll (`scripts/build_mod.sh`). Defines: XR_OS_WINDOWS, XR_USE_PLATFORM_WIN32, XRLOADER_DISABLE_EXCEPTION_HANDLING, JSON_USE_EXCEPTION=0, XR_CURRENT_API_*; NOT XRAPI_DLL_EXPORT. Extra libs: shlwapi, pathcch.
- `LoadLoader` just takes `&xrGetInstanceProcAddr`. No openxr_loader.dll anywhere. dxgi.dll is 4.2 MB.
- Test 261 (empty mod folder, only dxgi.dll): runtime found (SteamVR/OpenXR 2.18.4), Native stereo head-tracked with HUD panel from the first start.
- **Backed out on 2026-12-03.** The user measured about 10 % lower performance in the headset with the static loader than with the loader DLL (test PC: 38 / 27 / 42 fps against a steady 44-45). Cause not investigated. The source is back to the embedded-DLL version.

## Current state (2026-12-03)
- Release candidate for testers: `builds\WWMVR_0.10.22_testers.zip` (dxgi.dll with openxr_loader.dll embedded + README), confirmed "working well" by the user. Source: `wwmvr\wwmvr_src_0.10.22_dx12.tgz` (rebuilds to the same size, 5,899,264 bytes). Ignore `WWMVR_0.10.23_testers.zip` and `wwmvr_src_0.10.23_dx12.tgz` (static variant).
- Still unverified: the 21e scene detection in the creator and in cutscenes (needs a new character).
- For comparison: the FF16 mod ships openxr_loader.dll 1.1.65 as a separate file next to dinput8.dll.

## Test-PC recipe for the creator (NO LONGER AVAILABLE: the character was finished on 2026-12-02)
Menu -> Resume plays the cinematic (wait for fps to settle 20–200), then the Body Type page; Space -> Style page; Space -> customisation page. NEVER press further (finishing the character loses the state); kill the game after every test. Script: `cmd257` in the session outputs / `WhereWindsMeet__257_dx12creator7.cmd.ps1`.

## Not tested
- Leaving the creator into the world (cannot finish the character on the test PC).
- In-game wardrobe / appearance screens (assumed to be built the same way).
- AFR in the creator.

## Parked
AFR ghosting; recorder crash on live render-scale change (user: ignore); feedback on DLSS preset M.
