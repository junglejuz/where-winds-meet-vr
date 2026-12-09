#include <atomic>
#include <algorithm>
#include <intrin.h>
#include <cmath>
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <string>
#include "wwm_camera.h"
#include "MinHook.h"
#include "hook_util.h"
#include "config.h"
#include "log.h"
#include "config.h"

#include "safe_mem.h"
#include "render_res.h"
namespace so6vr {
int g_matchAspect = 1;   // config MatchWindowAspect
HWND g_gameWnd = nullptr; // the window of the game's swapchain (d3d_hooks.cpp)
bool HeadPeekPositions(const float* in, float g[3], float h[3]);
extern int g_posDiag;
extern float g_lastGameM[12], g_lastHeadM[12];
int g_cameraLog = 0;   // config CameraLog: 1 = log camera calls (first few + periodic summary)

bool HeadApplyTransform(const float* in, float* out);
bool HeadApplyProjection(float& l, float& r, float& d, float& u);
bool HeadTitleNow();

std::atomic<float> g_gameVFovDeg{0.0f};   // the game's own vertical field of view for the main camera, degrees
float GameVFovDeg() { return g_gameVFovDeg.load(std::memory_order_relaxed); }
// Test switch for the missing enemy level marks / health bars (0.10.44). The game draws them on the flat screen and in the
// first frames after entering the world, but not while the mod changes the camera (monitor dumps of 0.10.43: they are
// missing in the game's own picture, while chest and quest markers are there). Each value leaves one of the changes out:
//   1 = the culling camera keeps the game's own frustum      2 = the camera's position field is not written
//   3 = the game keeps its own field of view (picture distorted)   4 = 1 and 2 together
//   5 = the projection camera object gets the head view too
//   6 / 7 / 8 (0.10.45) = everything as normal, but the culling camera gets the GAME's own frustum back before the game's
//       next frame: at its next gamepad read (6), its next window-size question (7), the projection camera's next
//       BuildProjection (8). Theory after the 0.10.44 test (1 and 3 bring the marks back, and they only go away after a
//       zoom): the game steps its zoom from the frustum it READS from this camera. It reads the headset's, never
//       arrives at its own target, stays "zooming" for ever - and hides the marks while zooming.
//   9 / 10 (0.10.46) = the game's own frustum is given back at the ENTRY of the game function that sets the main camera's
//       projection (9) or of that function's caller (10). 0.10.45 log: the game calls BuildProjection for the main camera
//       0.02 ms before SetTransform, on the same thread, in every frame of a zoom - so whatever it reads, it reads at the
//       start of that routine, and culling comes after it. The functions are found at run time from the return addresses.
//   14 / 15 (0.10.47) = the headset's frustum as always, but the main camera keeps its OWN picture size (14), and its own
//       near / far too (15). 0.10.46 log: the game reads this camera back - its per-frame call asks for the camera's own
//       vertical angle with the window's shape (4946x4110), and its zoom call passed the 2473x2055 the MOD had put there
//       (the projection camera's DLSS input size). And 8 / 9 worked without the white edges after a visit to 0: in that
//       state the camera held the headset's angles with the window's size. So the size is the suspect.
int g_markTest = 0;
void CameraRestorePoint(int which);   // 1 gamepad read, 2 window-size question, 3 BuildProjection of the projection camera
int g_mirrorProjCam = 0;    // config MirrorProjectionCamera: also give the projection camera object the head view (test)
int g_camPosField = 1;      // config CameraPositionField: write the head-tracked position into the camera object
float g_cullMargin = 1.0f;   // must stay 1: the engine builds the foliage batches' CURRENT screen matrix from this camera's projection (test 129)   // config CullFovMargin (0 = off)
namespace {
constexpr uintptr_t kSetTransform = 0xa845d0, kBuildProj = 0xa85f50, kVtPerspective = 0x5609878;
const uint8_t kSigSetTransform[16] = {0x48,0x8b,0xc4,0x48,0x81,0xec,0xf8,0x00,0x00,0x00,0xc5,0xfc,0x10,0x02,0xc5,0xfc};
const uint8_t kSigBuildProj[16]    = {0x48,0x8b,0xc4,0x53,0x48,0x81,0xec,0xc0,0x00,0x00,0x00,0xc5,0xfa,0x10,0x84,0x24};

using PFN_SetTransform = void(__fastcall*)(void* cam, const float* m);
using PFN_BuildProj = void(__fastcall*)(void* cam, int w, int h, float l, float r, float d, float u, float n, float f);
PFN_SetTransform o_SetTransform = nullptr;
PFN_BuildProj o_BuildProj = nullptr;
// the game's own frustum of the culling camera (what it held when the mod last found it changed) and the restore points
struct OwnFrustum { bool have = false; int vp[2] = {}; float a[4] = {}; float nf[2] = {}; } g_own;
void* g_ownCam = nullptr; bool g_ownPending = false; DWORD g_stThread = 0; float g_lastH[4] = {};
uint64_t s_gameWrites = 0, s_restores[6] = {}, s_ptOn[6] = {}, s_ptOff[6] = {};
std::atomic<int> g_seqLeft{0};
void Seq(const char* what) { if (g_seqLeft.load(std::memory_order_relaxed) > 0 && g_seqLeft.fetch_sub(1) > 0) { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    LOGI("camera order: %s (thread %lu, %.2f ms)", what, GetCurrentThreadId(), double(t.QuadPart % (f.QuadPart * 100)) * 1000.0 / double(f.QuadPart)); } }
uintptr_t g_base = 0;
uint64_t s_cullSets = 0;

struct CamStat { uint64_t sets = 0, projs = 0; int w = 0, h = 0; float ang[4] = {}; float nf[2] = {}; float m[12] = {}; uintptr_t vt = 0; };
std::mutex g_m;
std::unordered_map<uintptr_t, CamStat> g_cams;
uintptr_t g_main = 0;
int g_logged = 0;

// main cameras: the one with the most SetTransform calls / the most full-size BuildProjection calls
uintptr_t g_mainT = 0, g_mainP = 0;
// The game's lighting rebuilds positions from depth with "horizontal tangent = vertical tangent * width / height"
// (CameraInfo.w = vertical FOV, ScreenInfo = size): it assumes square pixels, so the picture must have the
// headset frustum's shape (tests 114-116). render_res.cpp sees to that, for the window and for the render size.
struct PProj { int w = 0, h = 0; float a[4] = {}; float n = 0, f = 0; bool ok = false; } g_pProj;   // what the projection camera last got
uint64_t g_cntT = 0, g_cntP = 0;
std::unordered_map<uintptr_t, uint64_t> g_nT, g_nP;
std::mutex g_selM;
int g_renderW = 0, g_renderH = 0;

// ---- entry hooks of the game's camera routines (found at run time) -------------------------------------------------
// A stub that keeps every argument register and the flags, calls a plain function of the mod, and goes on into the
// game's function. (The functions' signatures are not known; nothing of theirs is touched.)
uintptr_t FunctionStart(void* inside) {
    DWORD64 base = 0; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)inside, &base, nullptr);
    for (int k = 0; rf && k < 8; ++k) {   // a chained entry (a split-off part of a function) -> its parent
        const uint8_t* ui = (const uint8_t*)(base + rf->UnwindData);
        if (!((ui[0] >> 3) & 0x4)) break;
        const size_t codes = (size_t(ui[2]) + 1) & ~size_t(1);
        rf = (PRUNTIME_FUNCTION)(ui + 4 + codes * 2);
    }
    return rf ? (uintptr_t)(base + rf->BeginAddress) : 0;
}
void __cdecl EntryHit1() { CameraRestorePoint(4); }
void __cdecl EntryHit2() { CameraRestorePoint(5); }
bool StubHook(uintptr_t target, void (__cdecl *cb)(), const char* name) {
    static const uint8_t pre[] = { 0x9C, 0x51, 0x52, 0x41,0x50, 0x41,0x51, 0x50, 0x41,0x52, 0x41,0x53, 0x48,0x81,0xEC,0x88,0,0,0,
        0xF3,0x0F,0x7F,0x44,0x24,0x20, 0xF3,0x0F,0x7F,0x4C,0x24,0x30, 0xF3,0x0F,0x7F,0x54,0x24,0x40, 0xF3,0x0F,0x7F,0x5C,0x24,0x50, 0xF3,0x0F,0x7F,0x64,0x24,0x60, 0xF3,0x0F,0x7F,0x6C,0x24,0x70,
        0x48,0xB8 };                                   // pushfq; push rcx rdx r8 r9 rax r10 r11; sub rsp,88h; save xmm0-5; mov rax, cb
    static const uint8_t post[] = { 0xFF,0xD0,       // call rax
        0xF3,0x0F,0x6F,0x44,0x24,0x20, 0xF3,0x0F,0x6F,0x4C,0x24,0x30, 0xF3,0x0F,0x6F,0x54,0x24,0x40, 0xF3,0x0F,0x6F,0x5C,0x24,0x50, 0xF3,0x0F,0x6F,0x64,0x24,0x60, 0xF3,0x0F,0x6F,0x6C,0x24,0x70,
        0x48,0x81,0xC4,0x88,0,0,0, 0x41,0x5B, 0x41,0x5A, 0x58, 0x41,0x59, 0x41,0x58, 0x5A, 0x59, 0x9D,
        0xFF,0x25,0,0,0,0 };                           // restore; jmp [rip+0] -> the game's function (MinHook's copy of its start)
    uint8_t* st = (uint8_t*)VirtualAlloc(nullptr, 256, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!st) return false;
    size_t o = 0; memcpy(st + o, pre, sizeof(pre)); o += sizeof(pre);
    uintptr_t cbp = (uintptr_t)cb; memcpy(st + o, &cbp, 8); o += 8;
    memcpy(st + o, post, sizeof(post)); o += sizeof(post);
    const size_t slot = o; uintptr_t zero = 0; memcpy(st + o, &zero, 8); o += 8;
    void* tramp = nullptr;
    if (MH_CreateHook((void*)target, st, &tramp) != MH_OK || !tramp) { LOGW("camera: entry hook %s at wwm.exe+%llx could not be made", name, (unsigned long long)(target - g_base)); return false; }
    memcpy(st + slot, &tramp, 8); FlushInstructionCache(GetCurrentProcess(), st, 256);
    if (MH_EnableHook((void*)target) != MH_OK) { LOGW("camera: entry hook %s at wwm.exe+%llx could not be switched on", name, (unsigned long long)(target - g_base)); return false; }
    LOGI("camera: entry hook %s at wwm.exe+%llx", name, (unsigned long long)(target - g_base));
    return true;
}
void* g_ret1 = nullptr; void* g_ret2 = nullptr;   // return addresses of the game's first BuildProjection call for the main camera
void EntryHooksInstall(void* ret1, void* ret2) {
    static bool done = false; if (done || g_markTest < 9 || !ret1) return;   // only when the test asks for it (the hooks stay for the session)
    done = true;
    uintptr_t lo = g_base, hi = g_base + 0x10000000ull;
    const uintptr_t f1 = FunctionStart(ret1), f2 = FunctionStart(ret2);
    LOGI("camera: the main camera's projection is set by the function at wwm.exe+%llx, called from the function at wwm.exe+%llx", (unsigned long long)(f1 - g_base), (unsigned long long)(f2 - g_base));
    if (f1 > lo && f1 < hi) StubHook(f1, EntryHit1, "1 (sets the projection)");
    if (f2 > lo && f2 < hi && f2 != f1) StubHook(f2, EntryHit2, "2 (its caller)");
}

void __fastcall hk_SetTransform(void* cam, const float* m) {
    uintptr_t c = (uintptr_t)cam;
    {
        std::lock_guard<std::mutex> lk(g_selM);
        // the main camera renders at the composite size (viewport +0xe8/+0xec); probes/reflections are smaller
        int vp[2] = {0, 0}; memcpy(vp, (const uint8_t*)cam + 0xe8, 8);
        if (vp[0] >= 480 && vp[1] >= 270 && vp[0] != vp[1] && (!g_renderW || (vp[0] == g_renderW && vp[1] == g_renderH) || (vp[0] >= 1280 && vp[1] >= 720))) {
            // The main camera stays the main camera for as long as the game keeps setting it. (Until 0.10.21 the camera
            // with the most calls since the start won: the character creator's portrait camera, set every frame
            // beside the world's, would have taken over after as many frames as the game had run before - and the
            // world's camera would have needed as long again to get head tracking back.)
            static uint64_t sinceMain = 0;
            uint64_t n = ++g_nT[c];
            if (c == g_mainT) { g_cntT = n; sinceMain = 0; }
            else if (!g_mainT ? n > 30 : (++sinceMain > 120 && n > 30)) { g_mainT = c; g_cntT = n; sinceMain = 0; g_nT.clear(); LOGI("camera: main transform camera %p (viewport %dx%d)", cam, vp[0], vp[1]); }
        }
    }
    if (g_cameraLog) {
        std::lock_guard<std::mutex> lk(g_m);
        CamStat& s = g_cams[c];
        s.sets++; memcpy(s.m, m, 48); s.vt = *(uintptr_t*)cam;
        if (g_logged < 12) { g_logged++;
            LOGI("cam SetTransform %p (vt rva %llx): [%.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f]", cam, (unsigned long long)(s.vt - g_base),
                 m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11]); }
    }
    if (c == g_mainT && g_posDiag) {   // diagnostic: the sequence of calls on the main camera (position, caller, thread)
        static uint64_t ncall = 0; ++ncall;
        if (ncall >= 4000 && ncall < 4040) {
            float px = -(m[0] * m[9] + m[1] * m[10] + m[2] * m[11]), py = -(m[3] * m[9] + m[4] * m[10] + m[5] * m[11]), pz = -(m[6] * m[9] + m[7] * m[10] + m[8] * m[11]);
            LOGI("posdiag: SetTransform call %llu thread %lu caller wwm.exe+%llx position (%.3f %.3f %.3f) t (%.3f %.3f %.3f) tick %llu", (unsigned long long)ncall, GetCurrentThreadId(),
                 (unsigned long long)((uintptr_t)_ReturnAddress() - g_base), px, py, pz, m[9], m[10], m[11], (unsigned long long)GetTickCount64());
        }
    }
    { static int was = -1; if (g_markTest != was) { was = g_markTest; g_seqLeft = 60; LOGI("camera: MarkTest %d", was); } }
    if (c == g_mainT) { Seq("SetTransform of the main camera");
        EntryHooksInstall(g_ret1, g_ret2);
        static DWORD rep = 0; const DWORD t = GetTickCount();
        if (t - rep >= 5000) { rep = t;
            LOGI("camera: culling frustum - the game asked for its own %llu times (last %.2f %.2f %.2f %.2f deg), the mod set the headset's %llu times | given back to the game: %llu after the projection camera, %llu at entry 1, %llu at entry 2 | entry calls on the camera's thread / other threads: %llu/%llu, %llu/%llu | MarkTest %d",
                 (unsigned long long)s_gameWrites, g_own.a[0] * 57.2958f, g_own.a[1] * 57.2958f, g_own.a[2] * 57.2958f, g_own.a[3] * 57.2958f, (unsigned long long)s_cullSets,
                 (unsigned long long)s_restores[3], (unsigned long long)s_restores[4], (unsigned long long)s_restores[5],
                 (unsigned long long)s_ptOn[4], (unsigned long long)s_ptOff[4], (unsigned long long)s_ptOn[5], (unsigned long long)s_ptOff[5], g_markTest);
            s_gameWrites = 0; s_cullSets = 0; for (int i = 0; i < 6; ++i) s_restores[i] = s_ptOn[i] = s_ptOff[i] = 0; }
    }
    if (c == g_mainT && HeadTrackedMode()) {
        float out[12];
        // diagnostic (StereoPosDiag): which fields of the two camera objects still hold the game's position from the
        // last frame (state after everything the game did with them), and which the head-tracked one
        { static float lastG[3], lastH[3]; static bool have = false; static int nlog = 0; static uint64_t nf = 0;
          if (g_posDiag && have && (++nf % 120 == 100) && nlog < 12) {
              float dx = lastH[0] - lastG[0], dy = lastH[1] - lastG[1], dz = lastH[2] - lastG[2];
              if (dx * dx + dy * dy + dz * dz > 0.0025f) {
                  nlog++;
                  for (int which = 0; which < 2; ++which) {
                      uintptr_t obj = which ? g_mainP : g_mainT; if (!obj) continue;
                      float buf[0x900 / 4]; if (!SafeRead(buf, (void*)obj, sizeof(buf))) continue;
                      std::string sg, sh; char t[32];
                      for (size_t j = 0; j + 3 <= sizeof(buf) / 4; ++j) {
                          if (fabsf(buf[j] - lastG[0]) < 0.01f && fabsf(buf[j + 1] - lastG[1]) < 0.01f && fabsf(buf[j + 2] - lastG[2]) < 0.01f) { snprintf(t, sizeof(t), " +0x%zx", j * 4); sg += t; }
                          if (fabsf(buf[j] - lastH[0]) < 0.01f && fabsf(buf[j + 1] - lastH[1]) < 0.01f && fabsf(buf[j + 2] - lastH[2]) < 0.01f) { snprintf(t, sizeof(t), " +0x%zx", j * 4); sh += t; }
                          // column layout: x at j, y at j+4, z at j+8 (3x4 matrix, translation in the last column)
                          if (j + 9 <= sizeof(buf) / 4) {
                              if (fabsf(buf[j] - lastG[0]) < 0.01f && fabsf(buf[j + 4] - lastG[1]) < 0.01f && fabsf(buf[j + 8] - lastG[2]) < 0.01f) { snprintf(t, sizeof(t), " col+0x%zx", j * 4); sg += t; }
                              if (fabsf(buf[j] - lastH[0]) < 0.01f && fabsf(buf[j + 4] - lastH[1]) < 0.01f && fabsf(buf[j + 8] - lastH[2]) < 0.01f) { snprintf(t, sizeof(t), " col+0x%zx", j * 4); sh += t; }
                          }
                      }
                      if (sg.size() > 300) sg.resize(300); if (sh.size() > 300) sh.resize(300);
                      LOGI("posdiag: %s camera %p: GAME position (%.3f %.3f %.3f) head position (%.3f %.3f %.3f); game at [%s ], head at [%s ]", which ? "projection" : "transform", (void*)obj,
                           lastG[0], lastG[1], lastG[2], lastH[0], lastH[1], lastH[2], sg.c_str(), sh.c_str());
                  }
              }
          }
          float tmp[12];
          if (g_posDiag && HeadPeekPositions(m, lastG, lastH)) have = true; (void)tmp;
        }
        if (HeadApplyTransform(m, out)) {
            o_SetTransform(cam, out);
            memcpy(g_lastGameM, m, 48); memcpy(g_lastHeadM, out, 48);
            // The caller (wwm.exe+0xa8bdc0: SetViewAndPosition(cam, view, pos)) stores the camera's world POSITION
            // separately at cam+0x70 (3 floats) before it calls this function, and the renderer builds its camera
            // position constant AND every per-object World*ViewProj from that field, not from the view matrix.
            // Left alone, most of the scene (terrain, buildings, the player) ignored head translation and the eye
            // offset of the game's own pass: "the ground moves with the headset" (ground-truth test 095).
            if (g_camPosField && g_markTest != 2 && g_markTest != 4) {
                float gp[3], hp[3];
                if (HeadPeekPositions(m, gp, hp)) memcpy((uint8_t*)cam + 0x70, hp, 12);
            }
            // The other camera object (the one that gets BuildProjection every frame): what view does IT hold?
            if (g_mainP && g_mainP != c) {
                static uint64_t n = 0; static int logs = 0;
                float pv[12], pp[3];
                if ((++n % 300 == 200) && logs < 8 && SafeRead(pv, (void*)(g_mainP + 0x10), 48) && SafeRead(pp, (void*)(g_mainP + 0x70), 12)) {
                    float dg = 0, dh = 0; for (int i = 0; i < 12; ++i) { dg = std::max(dg, fabsf(pv[i] - m[i])); dh = std::max(dh, fabsf(pv[i] - out[i])); }
                    logs++;
                    LOGI("camera: projection camera view vs transform camera: max diff to GAME matrix %.4f, to HEAD matrix %.4f; its position field (%.3f %.3f %.3f); view row0 (%.3f %.3f %.3f) t (%.2f %.2f %.2f)",
                         dg, dh, pp[0], pp[1], pp[2], pv[0], pv[1], pv[2], pv[9], pv[10], pv[11]);
                }
                if (g_mirrorProjCam || g_markTest == 5) {
                    o_SetTransform((void*)g_mainP, out);
                    float gp[3], hp[3];
                    if (g_camPosField && HeadPeekPositions(m, gp, hp)) memcpy((uint8_t*)g_mainP + 0x70, hp, 12);
                }
            }
            // This camera keeps the GAME's frustum (BuildProjection goes to another camera object every frame) and
            // the game culls with it: areas outside the flat game view were missing at fixed places in the headset
            // view (tests 075, first headset test). Give it the headset frustum, a little wider (CullFovMargin).
            if (g_cullMargin > 0.0f && o_BuildProj && g_markTest != 1 && g_markTest != 4) {
                float cur[4], nf[2]; int vp[2];
                memcpy(cur, (const uint8_t*)cam + 0x3e0, 16); memcpy(nf, (const uint8_t*)cam + 0x3f0, 8); memcpy(vp, (const uint8_t*)cam + 0xe8, 8);
                {   // the game's own frustum: what it last asked for itself (hk_BuildProj); before its first call, what the camera held
                    if (!g_own.have) { g_own.have = true; memcpy(g_own.a, cur, 16); memcpy(g_own.nf, nf, 8); memcpy(g_own.vp, vp, 8); }
                    g_ownCam = cam; g_stThread = GetCurrentThreadId();
                }
                float l = cur[0], r = cur[1], d = cur[2], u = cur[3];
                if (HeadApplyProjection(l, r, d, u) && nf[0] > 0.0f && nf[1] > nf[0] && vp[0] > 0 && vp[1] > 0) {
                    // The volumetric fog / light shafts are built with THIS camera's projection and applied with the
                    // other one's: any difference shows as translucent slabs (shadows of near trunks, magnified and
                    // displaced) that slide when the head turns - the "shadows attached to the HMD" of every headset
                    // test (user's video, tests 099-103: slabs change with CullFovMargin 1.0 / 1.1 / 1.6).
                    // So at margin 1 this camera gets exactly what the projection camera got, near/far included.
                    float want[4] = { atanf(tanf(l) * g_cullMargin), atanf(tanf(r) * g_cullMargin), atanf(tanf(d) * g_cullMargin), atanf(tanf(u) * g_cullMargin) };
                    if (fabsf(g_cullMargin - 1.0f) < 0.005f && g_pProj.ok) { memcpy(want, g_pProj.a, 16);
                        if (g_markTest != 15) { nf[0] = g_pProj.n; nf[1] = g_pProj.f; }
                        if (g_markTest != 14 && g_markTest != 15) { vp[0] = g_pProj.w; vp[1] = g_pProj.h; } }
                    {   // what the camera holds when the mod looks at it: logged when it changes
                        static int lw = 0, lh = 0, lm = -1, n = 0; static float la[4] = {}, ln[2] = {};
                        int cvp[2]; float cnf[2]; memcpy(cvp, (const uint8_t*)cam + 0xe8, 8); memcpy(cnf, (const uint8_t*)cam + 0x3f0, 8);
                        bool ch = cvp[0] != lw || cvp[1] != lh || lm != g_markTest || fabsf(cnf[0] - ln[0]) > 1e-4f || fabsf(cnf[1] - ln[1]) > 0.5f; for (int i = 0; i < 4; ++i) if (fabsf(cur[i] - la[i]) > 2e-4f) ch = true;
                        if (ch && n < 400) { n++; lw = cvp[0]; lh = cvp[1]; lm = g_markTest; memcpy(la, cur, 16); memcpy(ln, cnf, 8);
                            LOGI("camera state: before the mod's write the main camera holds %.3f %.3f %.3f %.3f deg, %dx%d, near %.3f far %.1f | the mod wants %.3f %.3f %.3f %.3f, %dx%d, near %.3f far %.1f | MarkTest %d",
                                 cur[0] * 57.2958f, cur[1] * 57.2958f, cur[2] * 57.2958f, cur[3] * 57.2958f, cvp[0], cvp[1], cnf[0], cnf[1],
                                 want[0] * 57.2958f, want[1] * 57.2958f, want[2] * 57.2958f, want[3] * 57.2958f, vp[0], vp[1], nf[0], nf[1], g_markTest); } }
                    float curNf[2]; memcpy(curNf, (const uint8_t*)cam + 0x3f0, 8);
                    bool diff = fabsf(curNf[0] - nf[0]) > 1e-6f || fabsf(curNf[1] - nf[1]) > 1e-3f;
                    for (int i = 0; i < 4; ++i) if (fabsf(want[i] - cur[i]) > 1e-6f) diff = true;
                    if (diff) {
                        o_BuildProj(cam, vp[0], vp[1], want[0], want[1], want[2], want[3], nf[0], nf[1]);
                        static int logs = 0; if (logs++ < 3) LOGI("camera: culling camera %p frustum %.1f %.1f %.1f %.1f deg -> %.1f %.1f %.1f %.1f deg", cam,
                            cur[0] * 57.2958f, cur[1] * 57.2958f, cur[2] * 57.2958f, cur[3] * 57.2958f, want[0] * 57.2958f, want[1] * 57.2958f, want[2] * 57.2958f, want[3] * 57.2958f);
                        s_cullSets++;
                        memcpy(g_lastH, want, 16); g_ownPending = true;
                    }
                }
            }
            return;
        }
    }
    o_SetTransform(cam, m);
}

void __fastcall hk_BuildProj(void* cam, int w, int h, float l, float r, float d, float u, float n, float f) {
    uintptr_t c = (uintptr_t)cam;
    {
        std::lock_guard<std::mutex> lk(g_selM);
        if (w >= 480 && h >= 270 && w != h) {   // (with an upscaler the main picture is far smaller than the window: 960x540 for DLSS Performance at 1080p)
            g_renderW = w; g_renderH = h;
            uint64_t k = ++g_nP[c];
            if (c == g_mainP) g_cntP = k;
            else if (k > g_cntP + 30) { g_mainP = c; g_cntP = k; LOGI("camera: main projection camera %p (%dx%d)", cam, w, h); }
        }
    }
    if (g_cameraLog) {
        std::lock_guard<std::mutex> lk(g_m);
        CamStat& s = g_cams[c];
        s.projs++; s.w = w; s.h = h; s.ang[0] = l; s.ang[1] = r; s.ang[2] = d; s.ang[3] = u; s.nf[0] = n; s.nf[1] = f; s.vt = *(uintptr_t*)cam;
        if (s.projs <= 3) LOGI("cam BuildProj %p (vt rva %llx) %dx%d angles L %.2f R %.2f D %.2f U %.2f deg near %.3f far %.1f", cam, (unsigned long long)(s.vt - g_base),
                               w, h, l * 57.2958f, r * 57.2958f, d * 57.2958f, u * 57.2958f, n, f);
    }
    if (c == g_mainP) { Seq("BuildProjection of the projection camera"); CameraRestorePoint(3); }
    if (c == g_mainT && c != g_mainP) {   // the game sets the main (culling) camera's projection itself: every frame of a zoom, and on a resize
        Seq("BuildProjection of the MAIN (culling) camera by the game");
        float before[4] = {}; memcpy(before, (const uint8_t*)cam + 0x3e0, 16);
        g_own.have = true; g_own.vp[0] = w; g_own.vp[1] = h; g_own.a[0] = l; g_own.a[1] = r; g_own.a[2] = d; g_own.a[3] = u; g_own.nf[0] = n; g_own.nf[1] = f; s_gameWrites++;
        void* bt[4] = {}; const USHORT nb = CaptureStackBackTrace(1, 3, bt, nullptr);
        static int logs = 0, lw = 0, lh = 0, lm = -1; static float la[4] = {}, ln[2] = {}; static void* ls = nullptr; static uint64_t same = 0;
        bool ch = w != lw || h != lh || lm != g_markTest || ls != bt[0] || fabsf(n - ln[0]) > 1e-4f || fabsf(f - ln[1]) > 0.5f;
        const float now4[4] = { l, r, d, u }; for (int i = 0; i < 4; ++i) if (fabsf(now4[i] - la[i]) > 2e-4f) ch = true;
        if (!ch) same++;
        else if (logs < 600) { logs++;
            LOGI("camera fov: the game asks %.3f %.3f %.3f %.3f deg, %dx%d, near %.3f far %.1f for the main camera (after %llu equal calls); the camera held %.3f %.3f %.3f %.3f | callers wwm.exe+%llx < +%llx < +%llx | MarkTest %d",
                 l * 57.2958f, r * 57.2958f, d * 57.2958f, u * 57.2958f, w, h, n, f, (unsigned long long)same, before[0] * 57.2958f, before[1] * 57.2958f, before[2] * 57.2958f, before[3] * 57.2958f,
                 (unsigned long long)((uintptr_t)bt[0] - g_base), (unsigned long long)((uintptr_t)bt[1] - g_base), (unsigned long long)((uintptr_t)bt[2] - g_base), g_markTest);
            same = 0; lw = w; lh = h; lm = g_markTest; ls = bt[0]; memcpy(la, now4, 16); ln[0] = n; ln[1] = f; }
        if (nb >= 2 && !g_ret1) { g_ret1 = bt[0]; g_ret2 = bt[1]; }
    }
    if (c == g_mainP && HeadTrackedMode()) {
        g_gameVFovDeg.store((d + u) * 57.29578f, std::memory_order_relaxed);   // what the game asked for (zoom while aiming?), before the headset's frustum replaces it
        if (g_markTest != 3) HeadApplyProjection(l, r, d, u);
        if (!HeadTitleNow()) { const float ang[4] = { l, r, d, u }; RenderResOnProjection(w, h, ang); }   // (title: keep the size, its frustum is the game's own)
        g_pProj.w = w; g_pProj.h = h; g_pProj.a[0] = l; g_pProj.a[1] = r; g_pProj.a[2] = d; g_pProj.a[3] = u; g_pProj.n = n; g_pProj.f = f; g_pProj.ok = true;
    }
    o_BuildProj(cam, w, h, l, r, d, u, n, f);
}

bool CheckSig(uintptr_t rva, const uint8_t* sig, const char* name) {
    uint8_t cur[16]; SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (void*)(g_base + rva), cur, 16, &got) || got != 16 || memcmp(cur, sig, 16) != 0) {
        LOGE("camera: %s at rva %llx has unexpected bytes (game updated or still packed); not hooked", name, (unsigned long long)rva);
        return false;
    }
    return true;
}
} // namespace

void CameraInstallLate() {
    static bool done = false;
    if (done) return;
    done = true;
    g_base = (uintptr_t)GetModuleHandleW(nullptr);
    if (CheckSig(kSetTransform, kSigSetTransform, "PerspectiveCamera::SetTransform"))
        Hook((void*)(g_base + kSetTransform), (void*)hk_SetTransform, (void**)&o_SetTransform, "PerspectiveCamera::SetTransform");
    if (CheckSig(kBuildProj, kSigBuildProj, "PerspectiveCamera::BuildProjection"))
        Hook((void*)(g_base + kBuildProj), (void*)hk_BuildProj, (void**)&o_BuildProj, "PerspectiveCamera::BuildProjection");
}

uintptr_t MainCamera() { return g_mainT; }

void CameraRestorePoint(int which) {
    if (which < 1 || which > 5) return;
    const bool own = GetCurrentThreadId() == g_stThread;
    if (own) s_ptOn[which]++; else s_ptOff[which]++;
    if (which == 2) Seq("window-size question"); else if (which == 4) Seq("ENTRY of the function that sets the projection"); else if (which == 5) Seq("ENTRY of its caller");
    if (!own || g_markTest != 5 + which || !g_ownPending || !g_own.have || !g_ownCam || !o_BuildProj || !HeadTrackedMode()) return;
    o_BuildProj(g_ownCam, g_own.vp[0], g_own.vp[1], g_own.a[0], g_own.a[1], g_own.a[2], g_own.a[3], g_own.nf[0], g_own.nf[1]);
    g_ownPending = false; s_restores[which]++;
}

void CameraReport(char* buf, size_t size) {
    if (!g_cameraLog) { snprintf(buf, size, "camera: off"); return; }
    std::lock_guard<std::mutex> lk(g_m);
    // the camera with the most SetTransform calls and the one with the most BuildProj calls
    uintptr_t bestT = 0, bestP = 0; uint64_t nT = 0, nP = 0;
    for (auto& kv : g_cams) { if (kv.second.sets > nT) { nT = kv.second.sets; bestT = kv.first; } if (kv.second.projs > nP) { nP = kv.second.projs; bestP = kv.first; } }
    std::string s = "camera:";
    auto dumpObj = [&](uintptr_t cam, const char* tag) {
        float f[16]; SIZE_T got = 0; char b[700];
        const CamStat& c = g_cams[cam];
        snprintf(b, sizeof(b), " | %s %p sets %llu projs %llu last SetTransform [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]", tag, (void*)cam,
                 (unsigned long long)c.sets, (unsigned long long)c.projs, c.m[0], c.m[1], c.m[2], c.m[3], c.m[4], c.m[5], c.m[6], c.m[7], c.m[8], c.m[9], c.m[10], c.m[11]);
        s += b;
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x40), f, 48, &got)) {
            snprintf(b, sizeof(b), " +0x40 [%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f]", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]); s += b; }
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x1e0), f, 36, &got)) {
            snprintf(b, sizeof(b), " +0x1e0 [%.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f]", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]); s += b; }
        if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0x3e0), f, 24, &got)) {
            snprintf(b, sizeof(b), " ang/nf [%.3f %.3f %.3f %.3f %.3f %.1f]", f[0], f[1], f[2], f[3], f[4], f[5]); s += b; }
        int vp[2]; if (ReadProcessMemory(GetCurrentProcess(), (void*)(cam + 0xe8), vp, 8, &got)) { snprintf(b, sizeof(b), " vp %dx%d", vp[0], vp[1]); s += b; }
    };
    if (bestT) dumpObj(bestT, "transform-cam");
    if (bestP && bestP != bestT) dumpObj(bestP, "proj-cam");
    snprintf(buf, size, "%s", s.c_str());
}
} // namespace so6vr
