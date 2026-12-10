#pragma once
#include <cstdint>
namespace so6vr {
// WWM camera (Messiah::PerspectiveCamera, 0x480 bytes):
//   +0x10  world transform, 12 floats (written by SetTransform, vfunc 8, RVA 0xa845d0)
//   +0x40  view = inverse(world), 12 floats
//   +0x3e0..0x3ec  frustum angles left/right/down/up (radians, positive), +0x3f0 near, +0x3f4 far
//   +0x3f8 projection matrix (64 bytes), built by RVA 0xa85f50 (cam, w, h, left, right, down, up, near, far)
//   +0xe8 / +0xec  viewport width / height
// Hooks are installed at the first Present (the exe is still packed when the mod loads). The two functions are found
// at run time (RTTI + first bytes, wwm_camera.cpp); the RVAs above are those of the build of 2026-11-14.
void CameraInstallLate();
void CameraReport(char* buf, size_t size);
uintptr_t MainCamera();             // the gameplay camera (0 until identified)
}
