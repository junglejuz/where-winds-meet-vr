# Game updates

The game is updated often. Each update moves the engine's code, so the mod must not hold addresses of the game.

## 2026-12-10: first update since the mod exists

wwm.exe went from 60892152 to 62642168 bytes. 0.10.50 checked 16 bytes at two fixed addresses, found other bytes and
skipped both camera hooks ("unexpected bytes ... not hooked"): no head tracking, no stereo, the picture flat in the
headset (`0 head-tracked`, `right-eye set-ups 0`). Everything on the Direct3D side kept working (bridge, DLSS, HUD,
enemy marks).

## 0.10.51: the two camera functions are searched at run time (wwm_camera.cpp, CameraInstallLate)

- `PerspectiveCamera::SetTransform`: virtual function 8 of `Messiah::PerspectiveCamera`. The class is found by its RTTI
  name `.?AVPerspectiveCamera@Messiah@@` (type descriptor -> complete object locator -> vtable). Checked against the 16
  known first bytes. Fallbacks: those bytes if they stand at one place in the code; the vtable's function with other
  bytes if it still reads 32 bytes from its second argument.
- `PerspectiveCamera::BuildProjection` (not virtual): its 16 first bytes; among several places the one next to
  SetTransform. Fallback: the same instructions with another stack size, within 0x8000 of SetTransform.
- The log says how each was found, its rva and 48 bytes of it; `NOT FOUND` lines if not.

What an update can still break:
- the layout of the camera object (transform +0x10, position +0x70, viewport +0xe8, frustum +0x3e0, near/far +0x3f0);
- the virtual function's index (8) or the arguments of the two functions;
- the constant-buffer layout the right-eye pass patches, the UI vertex layout the enemy marks rely on.
None of these can be searched; they show in the log (`head: applied`, `d12 stereo: right-eye set-ups`, `world marks`).

The other files with fixed addresses (native_stereo.cpp, image_quality.cpp, camera_probe.cpp, game_offsets.h) belong to
the D3D11 code of the earlier game this mod grew from; nothing in them is installed in Where Winds Meet.
