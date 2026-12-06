// Which camera draws the scene? (DX12)
// The character creator's pages with the customisation panels (and, presumably, every wardrobe / appearance screen
// built the same way) show a little scene of their own: the character stands at the world's origin and is filmed by
// a second camera through a long lens (4 m away, 12 degrees wide), while the world's camera - the one the mod turns
// with the head - keeps running and draws next to nothing. Head-tracked, the picture did not react to the head at
// all and hung in front of the face in 3D with the UI panel standing in the room (headset test of 0.10.21a; on the
// test PC: tests 253/254, d12const dumps: 390 view-projection matrices of the camera at (-0.07 1.70 4.17) against 44
// of the world camera at (347.5 40.3 -160.5)). A long-lens portrait is no VR scene either way: such a frame belongs
// on the flat screen, like the title.
// Found from the frame's constants, in every mode and also while the flat screen is shown: all view-projection
// matrices (x, y rows of any scale, a z row without direction, a unit w row at right angles to x and y) are sorted
// by viewing direction; the camera position follows from the three rows. When one camera that is NOT the tracked
// one has at least twice the matrices of the tracked one (and 60), another camera draws the scene.
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <vector>
#include "config.h"
#include "log.h"
#include "safe_mem.h"

namespace so6vr {
struct D12Region { uint8_t* cpu; size_t bytes; uint8_t* data; };
void D12ViewFrameRegions(std::vector<D12Region>& out);
bool HeadGameCamera(float pos[3]);   // wwm_head.cpp: where the game has the tracked camera (without the head)
void D12StreamCopy(uint8_t* dst, const uint8_t* src, size_t n);   // dx12_bridge.cpp: streaming loads (upload memory is write-combined)
extern int g_camLockFlat;            // config CameraLockedFlat

namespace {
std::atomic<bool> s_other{false};
struct Bucket { float d[3]; int n; bool hasPos; float p[3]; };
}
bool D12SceneOtherCamera() { return s_other.load(std::memory_order_relaxed); }

// Render thread, at Present after D12ViewPickFrame.
void D12SceneScan() {
    static uint64_t frame = 0; static int score = 0; static uint64_t sScans = 0, sTrue = 0; static int lastMain = 0, lastOther = 0; static float lastP[3] = {};
    if (!g_camLockFlat || !HeadTrackedMode()) { if (s_other.exchange(false)) LOGI("scene: flat screen for scenes of another camera switched off"); score = 0; return; }
    // How often: every 2nd frame while another camera has the scene, every 4th otherwise (0.10.40). The scan cost the
    // alternate-eye modes half their frame rate on the user's PC from 0.10.21d on (90 -> 35 fps, CPU and GPU idle):
    // without the two-pass mode's snapshots the regions were read out of write-combined upload memory with ordinary
    // loads - the trap of stage 4 again. They are now read with streaming loads, like the snapshots.
    ++frame; if (frame % (s_other.load(std::memory_order_relaxed) ? 2 : 4)) return;
    LARGE_INTEGER q0; QueryPerformanceCounter(&q0); static double sMs = 0, sMsMax = 0; static uint64_t sBytes = 0, sDirect = 0;
    float tc[3]; if (!HeadGameCamera(tc)) return;
    std::vector<D12Region> regs; D12ViewFrameRegions(regs);
    Bucket b[48]; int nb = 0; static std::vector<uint8_t> tmp;
    for (auto& r : regs) {
        const float* f = (const float*)r.data; size_t n = r.bytes / 16;
        if (!f) { if (r.bytes > (4u << 20) || (uintptr_t(r.cpu) & 15)) continue; tmp.resize((r.bytes + 63) & ~size_t(63)); D12StreamCopy(tmp.data(), r.cpu, r.bytes & ~size_t(15)); f = (const float*)tmp.data(); sDirect += r.bytes; }
        sBytes += r.bytes;
        for (size_t i = 0; i + 4 <= n; ++i) {
            const float* g2 = f + (i + 2) * 4;
            if (!(g2[3] > 1e-4f && g2[3] <= 1.0f) || fabsf(g2[0]) > 1e-2f || fabsf(g2[1]) > 1e-2f || fabsf(g2[2]) > 1e-2f) continue;
            const float* g0 = f + i * 4; const float* g1 = g0 + 4; const float* g3 = g0 + 12;
            const float l3 = g3[0] * g3[0] + g3[1] * g3[1] + g3[2] * g3[2]; if (!(fabsf(l3 - 1.0f) < 4e-3f)) continue;
            if (g3[0] == 0.0f && g3[1] == 0.0f) continue;   // the UI's projection (looks straight along z from the middle of the screen)
            const float l0 = sqrtf(g0[0] * g0[0] + g0[1] * g0[1] + g0[2] * g0[2]), l1 = sqrtf(g1[0] * g1[0] + g1[1] * g1[1] + g1[2] * g1[2]);
            if (!(l0 > 0.2f && l0 < 200.0f && l1 > 0.2f && l1 < 200.0f)) continue;
            if (fabsf(g0[0] * g3[0] + g0[1] * g3[1] + g0[2] * g3[2]) > 0.02f * l0 || fabsf(g1[0] * g3[0] + g1[1] * g3[1] + g1[2] * g3[2]) > 0.02f * l1) continue;
            int k = 0; for (; k < nb; ++k) if (fabsf(b[k].d[0] - g3[0]) < 0.01f && fabsf(b[k].d[1] - g3[1]) < 0.01f && fabsf(b[k].d[2] - g3[2]) < 0.01f) break;
            if (k == nb) { if (nb == 48) { i += 3; continue; } memcpy(b[k].d, g3, 12); b[k].n = 0; b[k].hasPos = false; nb++; }
            b[k].n++;
            if (!b[k].hasPos && fabsf(g0[3]) + fabsf(g1[3]) + fabsf(g3[3]) > 1e-3f) {
                // camera position c: every row gives row.c + w = 0
                const double a[3][3] = { { g0[0], g0[1], g0[2] }, { g1[0], g1[1], g1[2] }, { g3[0], g3[1], g3[2] } }; const double t[3] = { -g0[3], -g1[3], -g3[3] };
                const double c0[3] = { a[1][1] * a[2][2] - a[1][2] * a[2][1], a[1][2] * a[2][0] - a[1][0] * a[2][2], a[1][0] * a[2][1] - a[1][1] * a[2][0] };
                const double det = a[0][0] * c0[0] + a[0][1] * c0[1] + a[0][2] * c0[2];
                if (fabs(det) > 1e-9) {
                    const double c1[3] = { a[0][2] * a[2][1] - a[0][1] * a[2][2], a[0][0] * a[2][2] - a[0][2] * a[2][0], a[0][1] * a[2][0] - a[0][0] * a[2][1] };
                    const double c2[3] = { a[0][1] * a[1][2] - a[0][2] * a[1][1], a[0][2] * a[1][0] - a[0][0] * a[1][2], a[0][0] * a[1][1] - a[0][1] * a[1][0] };
                    for (int j = 0; j < 3; ++j) b[k].p[j] = float((c0[j] * t[0] + c1[j] * t[1] + c2[j] * t[2]) / det);
                    b[k].hasPos = true;
                }
            }
            i += 3;
        }
    }
    // The frame's per-view blocks (one per camera and target size: view-projection at rows 0-3, camera position at
    // row 18) decide which direction belongs to which camera. A position worked out of a matrix alone does not:
    // in cutscenes the game writes its matrices relative to a point near the camera, and 0.10.21d took every
    // close-up for "another camera" - the cinematic jumped between flat screen and 3D every few seconds (user's
    // log of 0.10.21d: 25 switches in 4 minutes).
    struct Cam { float d[3]; float p[3]; double area; }; Cam cams[24]; int nc = 0; double maxArea = 0;
    { bool D12ViewMainBlock(int, const uint8_t**, unsigned*, unsigned*); const uint8_t* D12ViewSnapOf(const uint8_t*, size_t);
      const uint8_t* blk = nullptr; unsigned w = 0, h = 0; float buf[96 * 4];
      for (int ci = 0; ci < 24 && D12ViewMainBlock(ci, &blk, &w, &h); ++ci) {
          const uint8_t* sn = D12ViewSnapOf(blk, sizeof(buf)); const float* f = (const float*)sn;
          if (!f) { if (!SafeRead(buf, blk, sizeof(buf))) continue; f = buf; }
          const float l = sqrtf(f[12] * f[12] + f[13] * f[13] + f[14] * f[14]); if (!(l > 0.5f && l < 2.0f)) continue;
          if (f[12] == 0.0f && f[13] == 0.0f) continue;   // the UI's
          Cam& c = cams[nc++]; for (int j = 0; j < 3; ++j) { c.d[j] = f[12 + j] / l; c.p[j] = f[72 + j]; } c.area = double(w) * h; if (c.area > maxArea) maxArea = c.area;
      } }
    auto nearTc = [&](const float* p) { const float dx = p[0] - tc[0], dy = p[1] - tc[1], dz = p[2] - tc[2]; return dx * dx + dy * dy + dz * dz < 16.0f; };   // within 4 m of the tracked camera (head offset, last frame's place)
    auto sameDir = [](const float* a, const float* b2) { return fabsf(a[0] - b2[0]) < 0.02f && fabsf(a[1] - b2[1]) < 0.02f && fabsf(a[2] - b2[2]) < 0.02f; };
    int mainN = 0, otherN = 0, oi = -1;
    for (int k = 0; k < nb; ++k) {
        bool isMain = b[k].hasPos && nearTc(b[k].p), isOther = false; const float* op = nullptr;
        for (int c = 0; c < nc; ++c) {
            if (!sameDir(cams[c].d, b[k].d)) continue;
            if (nearTc(cams[c].p)) isMain = true;
            else if (cams[c].area >= 0.5 * maxArea) { isOther = true; op = cams[c].p; }   // a camera of its own with a full-size picture
        }
        if (isMain) mainN += b[k].n;
        else if (isOther && b[k].n > otherN) { otherN = b[k].n; oi = k; memcpy(b[k].p, op, 12); }
    }
    // Second evidence: the camera of the frame's main view (the per-view block most of the frame's draws bind,
    // dx12_view.cpp) is not the tracked one. Menus with a backdrop scene of their own (user's log of 0.10.24:
    // main view at (-12 2.5 35), (33.9 2.3 -139.5), (36 1.2 24.5) with the tracked camera at -2771 ...) draw few or
    // no matrices of the form counted above and stayed in 3D with a picture that ignored the head.
    bool viewOther = false; float vc[3] = {};
    { bool D12FrameView(float cam[3], float vp[16]); float vvp[16];
      if (D12FrameView(vc, vvp) && fabsf(vc[0]) + fabsf(vc[1]) + fabsf(vc[2]) > 0.5f && !nearTc(vc)) viewOther = true; }
    // (once found, the scene stays "another camera's" on weaker evidence: the creator's first pages draw the character
    // with as few as 50 matrices and would flicker between the two states)
    const bool yes = viewOther || (s_other.load() ? (otherN >= 30 && 2 * otherN >= mainN) : (otherN >= 60 && otherN >= 2 * mainN));
    if (viewOther && oi < 0) { memcpy(lastP, vc, 12); }
    sScans++; if (yes) sTrue++;
    { LARGE_INTEGER q1, qf; QueryPerformanceCounter(&q1); QueryPerformanceFrequency(&qf); const double ms = double(q1.QuadPart - q0.QuadPart) * 1000.0 / double(qf.QuadPart); sMs += ms; if (ms > sMsMax) sMsMax = ms; }
    lastMain = mainN; lastOther = otherN; if (oi >= 0) memcpy(lastP, b[oi].p, 12);
    // Leaving needs better evidence than entering. In the wardrobe (user's log of 0.10.22) a third of the frames
    // carry no matrices of the portrait camera at all (the menu presents faster than it draws the scene, and more so
    // while its camera moves): the count ran down to 0 about every 5 s and the picture jumped to 3D and back.
    // While the scene is another camera's: a frame without it counts against only if the tracked camera draws a real
    // scene in it (60 matrices; the world had 292-532, the wardrobe's empty frames 9-70 ... so 80), otherwise only
    // 3 s without any frame of the other camera end it.
    static DWORD lastYes = 0; const DWORD nowT = GetTickCount();
    if (yes) lastYes = nowT;
    if (!s_other.load()) score += yes ? 1 : -1;
    else if (yes) score = 8;
    else if (mainN >= 80) score -= 1;
    else if (nowT - lastYes > 3000) score = 0;
    if (score < 0) score = 0; if (score > 8) score = 8;
    if (!s_other.load() && score >= 8) {
        s_other = true;
        LOGI("scene: another camera draws this scene (%d view-projection matrices of the camera at %.2f %.2f %.2f against %d of the head-tracked one at %.2f %.2f %.2f): flat screen", otherN, lastP[0], lastP[1], lastP[2], mainN, tc[0], tc[1], tc[2]);
    } else if (s_other.load() && score == 0) {
        s_other = false;
        LOGI("scene: the head-tracked camera draws the scene again (%d matrices, largest other camera %d): head tracking", mainN, otherN);
    }
    static DWORD t0 = 0; const DWORD t = GetTickCount();
    if (t - t0 >= 5000) { t0 = t; LOGI("scene check: %llu frames looked at, another camera ahead in %llu | now: tracked camera %d matrices, largest other %d at (%.2f %.2f %.2f), %d directions, flat %d", (unsigned long long)sScans, (unsigned long long)sTrue, lastMain, lastOther, lastP[0], lastP[1], lastP[2], nb, (int)s_other.load());
        LOGI("scene check cost: %.2f ms per look (longest %.2f ms), %.0f KB of constants per look, %.0f KB of them read from upload memory", sScans ? sMs / sScans : 0.0, sMsMax, sScans ? sBytes / 1024.0 / sScans : 0.0, sScans ? sDirect / 1024.0 / sScans : 0.0);
        sScans = sTrue = 0; sMs = sMsMax = 0; sBytes = sDirect = 0; }
}
} // namespace so6vr
