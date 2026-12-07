# Where Winds Meet VR (WWMVR)

A native VR mod for **Where Winds Meet** (NetEase, Messiah engine), DirectX 12. Real stereo for both eyes, head
tracking, the game's HUD on a panel in front of you, DLSS with foveation. OpenXR.

Status: **test builds** (current: 0.10.36-dx12). It is an online game with an account; the mod is a DLL the game
loads and it does not touch the network or the game's files, but use it at your own risk.

## Install (players)

1. Copy `dxgi.dll` next to `wwm.exe` (`...\wwm_standard\Engine\Binaries\Win64r\`). That is the whole install; the
   OpenXR loader is inside the DLL and is written to the mod folder on first start.
2. Game: DirectX 12, frame generation off. Windows: **Hardware-accelerated GPU scheduling (HAGS) off** - see
   [docs/HAGS.md](docs/HAGS.md).
3. Start your OpenXR runtime (SteamVR etc., not as administrator), then the game.

Settings, log and recordings live in `%LOCALAPPDATA%\WWMVR\` (`config.txt`, `wwmvr.log`). In game: **L3+R3** or
**Insert** opens the mod's panel. The full player instructions are in [docs/TESTER_README.txt](docs/TESTER_README.txt).

## What is in here

| Path | What |
|---|---|
| `src/mod/` | the mod. `dllmain.cpp` (entry, version), `d3d_hooks.cpp` (DXGI), `dx12_*.cpp` (the DX12 path: probe, mirror lists, bridge to the headset, foveated DLSS, history), `wwm_*.cpp` (camera, head, stereo, HUD), `xr_runtime.cpp` (OpenXR), `menu_options.cpp` (the panel), `config.cpp` |
| `vrkit/` | shared VR mod kit: in-headset panel (Dear ImGui), options, gamepad input, video recorder |
| `gen/` | the dxgi.dll proxy thunks (`scripts/gen_proxy.py`) |
| `scripts/` | build scripts (Linux cross-build) |
| `tools/` | analysis scripts used during development |
| `FINDINGS.md` | the development log: everything learned about the engine and every dead end, oldest first |
| `docs/` | topic notes: [HAGS](docs/HAGS.md), [Fast AER](docs/FAST_AER.md) |

`src/loader`, `src/common`, `scripts/build.sh` and the D3D11 parts of `src/mod` are from the early D3D11 stage and are
not part of the current build.

## Build

Cross-built on Linux with clang-cl / lld-link (LLVM 22) against the MSVC STL and the Windows SDK.

```
bash scripts/setup_env.sh /path/to/toolchain.zip   # once: LLVM 22, MinHook, OpenXR 1.1.65 into /opt
bash scripts/build_mod.sh                          # -> dist/mod/dxgi.dll
```

`toolchain.zip` is a copy of the MSVC include/lib folders and the Windows SDK 10.0.28000.0 (`include/`, `lib/x64/`,
`Include/<ver>/{ucrt,um,shared}`, `Lib/<ver>/{um,ucrt}/x64`); it is not in this repository because it cannot be
redistributed. Paths are set in `scripts/env.sh`. `src/mod/loader_blob.cpp` embeds
`/opt/so6deps/openxr_loader/x64/bin/openxr_loader.dll`.

A build with Visual Studio on Windows should also work (C++20, `/MT`, link the libraries listed at the end of
`scripts/build_mod.sh`, module definition `gen/dxgi.def`) but has not been set up.

## Licence

GNU General Public License v3 - see [LICENSE](LICENSE). Third-party parts keep their own licences: Dear ImGui (MIT),
MinHook (BSD 2-clause), OpenXR SDK (Apache 2.0), RenderDoc API header (MIT).

## Builds and their source

Every build that goes to a tester carries the source it was built from. `scripts/stage_testbuild.sh <build id>`
refuses a dirty working tree, builds from the commit and stages the DLLs together with `src/wwmvr_src_<build id>_<commit>.zip`
(git archive of that commit) and `src/wwmvr_history_<build id>_<commit>.bundle` (the whole history; restore with
`git clone <bundle> wwmvr`). On the test PC a build lives in `builds\<build id>\` with its `src\` folder next to
the DLL. A build without its `src\` folder is not finished.
