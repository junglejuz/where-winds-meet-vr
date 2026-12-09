// WWM native stereo by command-list replay (see wwm_stereo.h for how Messiah feeds its constants).
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "wwm_stereo.h"
#include "wwm_hud.h"
#include "wwm_history.h"
#include "config.h"
#include "log.h"
#include "vrs.h"
#include "render_res.h"
#include "mod_paths.h"
#include "head_tracking.h"
#include "xr_runtime.h"

namespace so6vr {
std::atomic<float> g_d12EyeOffX{0.0f}, g_d12TanSum{0.0f};   // the right-eye pass's eye-to-eye distance (game units) and left + right tangent of the view
bool HeadKnownPosition(const float cam[3], float* expX, float* expY);
bool HeadGamePosition(const float cam[3], float gpos[3]);   // wwm_head.cpp
extern int g_d12Test;
bool g_stereoOn = true;   // rings and lists are always tracked (head-tracked frame matching needs the per-view block)
int g_stereoReplay = 0;          // config StereoReplay: 0 off, 1 replay the frame for the right eye
float g_stereoIpd = 0.064f;      // config StereoIpd (metres)
float g_stereoUnits = 1.0f;
int g_testZero = 0;              // config StereoTestZero: replay with zero-filled rings (does the replay read our uploads?)
uint64_t s_sameMem = 0, s_otherMem = 0;
int g_dumpRepeat = 1;            // config StereoDumpRepeat (diagnostic)
float g_testShift = 0.0f;        // config StereoTestShift (clip-space x shift of the game's own pass, diagnostic)
int g_posDiag = 0;
float g_lastGameM[12] = {}, g_lastHeadM[12] = {};   // last view matrix from the game / given to it (wwm_camera.cpp)
bool LoadConfigPath(const std::wstring& path, bool createDefault);
int g_relPure = 1;              // config StereoRelRowsPure: camera-relative rows get no eye translation when the position patch is on
std::wstring g_dumpDir;                      // debug capture: dumps go here (ends with \\); empty = the mod folder
std::atomic<int> g_ringsReq{0};              // debug capture: 1 = write one frame of constants to <g_dumpDir>rings.bin, 2 = done
std::wstring DumpBase() { return g_dumpDir.empty() ? ModDir() + L"\\" : g_dumpDir; }
std::wstring g_dumpTag; int g_dumpStep = 1;   // file-name prefix and pixel step of eye / UI dumps (F11 dumps: numbered, reduced)
std::atomic<bool> g_dumpKey{false};          // F11 pressed (d3d_hooks.cpp)
int g_fixCamPos = 1;            // config FixCameraPosition
std::string UpscalerModules();
int g_oldShortcut = 0;          // config StereoOldShortcut (test): the 0.9.23 depth-row shortcut that drops most object matrices
int g_blockRel = 0;             // config StereoBlockRel: per-view blocks keep the camera position and get shifted camera-relative rows
uint64_t s_posBlockKept = 0;
int g_groupDiag = 0;            // config StereoGroupDiag: per-frame object-matrix statistics in the capture log (large)
int g_uvGroups = 1;             // config StereoUvGroups: world->UV matrices get the UV form of the eye transform
int g_originMono = 1;           // config StereoOriginMono: no right-eye replay while the camera is at the origin (title / login)
uint64_t s_originFrames = 0, s_viewFallback = 0, s_extraSkip = 0;
int g_extraSkip = 0;            // config StereoExtraCamSkip: do not show frames that contain the extra origin camera
extern std::atomic<bool> g_captureLog; bool HistSampling();
int g_patchPos = 1;              // config StereoPatchPosition: move camera position / camera->world / view matrices for the right eye
int g_stereoGroups = 1;          // config StereoPatchGroups: patch World*ViewProj matrices in per-object blocks (most objects use these)
int g_stereoUpload = 1;          // config StereoUploadMode: 1 = NO_OVERWRITE into the recorded ring version after a GPU wait, 0 = DISCARD          // config StereoPatchGroups: also patch every VP*affine 4-register group (GPU hang risk, test 045)      // config StereoWorldUnitsPerMetre
int g_stereoDumpAt = 0;          // config DebugDumpEyesAtSec: write both eyes (BMP) once, this many seconds after the first replay

std::recursive_mutex g_immLock;  // serialises the game's immediate-context Map/Unmap with the replay

extern int g_d12Test; std::atomic<uint64_t> g_lightRelRows{0};
// ---- scenes attached to the camera ---------------------------------------------------------------------------------
// The character creator (and whatever else the game builds that way) hangs its whole scene on the camera: the mod
// turns the camera with the head, the scene turns with it, the picture does not change - and in the headset the 3D
// picture sticks to the face while the UI panel stays in the room (headset test of 0.10.21a; in the recording the
// picture stands still while the pose label swings by 40 degrees). Such a scene belongs on the flat screen.
// Found from the right eye's own work: the w row of every object matrix (World * ViewProj; free of the projection
// jitter) is noted per frame. When the head has turned since the last frame those rows must all have changed; if
// most of them are the same again and again, the objects are turning with the camera.
int g_camLockFlat = 1;   // config CameraLockedFlat
static std::mutex s_clMu; static std::vector<uint64_t> s_clNow, s_clPrev; static float s_clPrevF[3]; static bool s_clPrevOk = false;
static int s_clScore = 0; static std::atomic<bool> s_clLocked{false}; static float s_clPos[3]; static std::atomic<uint64_t> s_clSeenTick{0}, s_clSamples{0}, s_clSame{0};
static inline void CamLockNote(const float* r) {
    auto q = [](float v, double k) { return (uint64_t)(int64_t)llround(double(v) * k); };
    uint64_t h = 1469598103934665603ull; for (uint64_t x : { q(r[0], 20000.0), q(r[1], 20000.0), q(r[2], 20000.0), q(r[3], 200.0) }) { h ^= x; h *= 1099511628211ull; }
    std::lock_guard<std::mutex> l(s_clMu); if (s_clNow.size() < 8192) s_clNow.push_back(h);
}
bool StereoCamLocked(float pos[3]) {
    if (!s_clLocked.load(std::memory_order_relaxed)) return false;
    if (!g_camLockFlat || GetTickCount64() - s_clSeenTick.load() > 60000) {   // switched off, or the camera has not been at that place for a minute
        s_clLocked = false; s_clScore = 0; s_clPrevOk = false; LOGI("camera lock: released (%s)", g_camLockFlat ? "the camera has left the place" : "CameraLockedFlat = 0"); return false;
    }
    memcpy(pos, s_clPos, 12); return true;
}
void StereoCamLockSeen(bool isNear) { if (isNear) s_clSeenTick.store(GetTickCount64()); }
// after a frame's constants have been patched for the right eye; vp = the frame's main view-projection, cam = its camera
void StereoCamLockAfterPatch(const float* vp, const float* cam) {
    std::vector<uint64_t> now; { std::lock_guard<std::mutex> l(s_clMu); now.swap(s_clNow); }
    float f[3] = { vp[12], vp[13], vp[14] }; float ln = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]); if (ln < 1e-6f) return; for (float& x : f) x /= ln;
    std::sort(now.begin(), now.end());
    if (s_clPrevOk && now.size() >= 4 && s_clPrev.size() >= 4 && !s_clLocked.load()) {
        const float cx = f[1] * s_clPrevF[2] - f[2] * s_clPrevF[1], cy = f[2] * s_clPrevF[0] - f[0] * s_clPrevF[2], cz = f[0] * s_clPrevF[1] - f[1] * s_clPrevF[0];
        if (cx * cx + cy * cy + cz * cz > 2.6e-3f * 2.6e-3f) {   // the head turned by more than 0.15 degrees since the last frame
            size_t same = 0; for (uint64_t h : now) if (std::binary_search(s_clPrev.begin(), s_clPrev.end(), h)) same++;
            const bool att = same * 10 >= now.size() * 6;
            s_clSamples++; if (att) s_clSame++;
            s_clScore += att ? 1 : -3; if (s_clScore < 0) s_clScore = 0; if (s_clScore > 40) s_clScore = 40;
            if (s_clScore >= 20 && g_camLockFlat) {
                memcpy(s_clPos, cam, 12); s_clSeenTick.store(GetTickCount64()); s_clLocked = true;
                LOGI("camera lock: the scene turns with the camera (%zu of %zu object matrices unchanged while the head turned, 20 frames in a row) at %.1f %.1f %.1f -> flat screen until the camera leaves this place", same, now.size(), cam[0], cam[1], cam[2]);
            }
        }
    }
    s_clPrev.swap(now); memcpy(s_clPrevF, f, 12); s_clPrevOk = true;
    static DWORD t0 = 0; DWORD t = GetTickCount(); if (t - t0 >= 5000) { t0 = t; LOGI("camera lock: %llu frames with the head turning, in %llu of them the objects turned along (score %d, locked %d)", (unsigned long long)s_clSamples.exchange(0), (unsigned long long)s_clSame.exchange(0), s_clScore, (int)s_clLocked.load()); }
}

namespace {
using Snap = std::shared_ptr<std::vector<uint8_t>>;
struct Ring { void* ptr = nullptr; bool open = false; Snap snap; uint64_t gen = 0; const void* fixedSnap = nullptr; };
uint64_t g_gen = 1;   // frame generation: a ring belongs to this frame when it was unmapped since the last Present
std::unordered_map<ID3D11Resource*, Ring> g_rings;
// What a recorded command list draws into (noted while the game records it on a deferred context).
struct ListTag { uint16_t sceneBinds = 0; uint16_t colorBinds = 0, depthOnlyBinds = 0; uint16_t dw = 0, dh = 0; bool mixedDepth = false; };
struct Exec { ListTag tag; ID3D11CommandList* cl = nullptr; std::vector<std::pair<ID3D11Resource*, Snap>> rings;
              // or one of the game's immediate-context clears between the lists (cl == nullptr)
              ID3D11DepthStencilView* dsv = nullptr; UINT dsFlags = 0; float z = 0; UINT8 st = 0;
              ID3D11RenderTargetView* rtv = nullptr; float col[4] = {}; };
std::atomic<uint64_t> s_immDsClears{0}, s_immRtClears{0}, s_defDsClears{0};
bool g_vrsImmUsed = false;
thread_local std::unordered_map<ID3D11DeviceContext*, ListTag> t_tags;
std::mutex g_tagM; std::unordered_map<ID3D11CommandList*, ListTag> g_tags;
std::vector<Exec> g_execs;              // this frame's executions with the ring versions they saw
ID3D11Resource* g_final = nullptr;      // the game's composite target (copied to the back buffer next frame)
ID3D11Resource* g_backbuffer = nullptr; // current back buffer (identity only)
bool g_cleanLeftValid = false;          // g_eye[0] = this frame's left eye without UI; F gets it back before the game copies F
ID3D11Resource* g_prevTex = nullptr;    // where the game saved the previous frame (frame-start copy of F), referenced
ID3D11Resource* g_prevTexB = nullptr;   // the other one of the pair (the game alternates): F of two frames ago
ID3D11Texture2D* g_eyeR2 = nullptr;     // right eye of two frames ago
ID3D11Texture2D* g_savePrev[2] = {};    // the left eye's content of both previous-frame textures during the replay
UINT g_scW = 0, g_scH = 0;
thread_local bool t_replay = false;
ID3D11Texture2D* g_eye[2] = {};
UINT g_eyeW = 0, g_eyeH = 0; DXGI_FORMAT g_eyeFmt = DXGI_FORMAT_UNKNOWN;

// stats
uint64_t s_frames = 0, s_replays = 0, s_noView = 0, s_skipOpen = 0, s_rowsPatched = 0, s_ringUploads = 0, s_lists = 0, s_badXf = 0;
double s_ms = 0, s_msMax = 0;
uint64_t g_stereoFrames = 0;

// Is [p, p+n) committed, writable memory? (0.9.6 crashed in the ring upload when the game menu opened: a mapped
// ring ended before 64 KB.)
bool Writable(const void* p, size_t n) {
    const uint8_t* q = static_cast<const uint8_t*>(p); const uint8_t* end = q + n;
    while (q < end) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(q, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) return false;
        DWORD pr = mi.Protect & 0xff;
        if (!(pr == PAGE_READWRITE || pr == PAGE_WRITECOPY || pr == PAGE_EXECUTE_READWRITE) || (mi.Protect & PAGE_GUARD)) return false;
        q = static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
    }
    return true;
}
uint64_t s_badMap = 0;
bool IsRing(ID3D11Resource* r) {
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    return d.ByteWidth == 65536 && d.Usage == D3D11_USAGE_DYNAMIC && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER);
}

struct ViewRows { float vp0[4], vp1[4], vp3[4], uv0[4], uv1[4], rel0[4]; float vp[16]; float cam[3]; float p00, p11; bool ok = false; };
ViewRows g_frameView; bool g_frameViewOk = false;

bool Close(float a, float b) { return fabsf(a - b) <= 1e-6f * (fabsf(b) > 1.0f ? fabsf(b) : 1.0f); }

// Find this frame's main per-view block: c20 = (W, H, 1/W, 1/H) of the composite, c19 = (near, far, ?, vfov).

uint64_t s_fvHeadScale = 0, s_fvHead = 0, s_noRingFrames = 0, s_fvC20 = 0, s_fvC19 = 0, s_fvP = 0, s_fvW3 = 0, s_fvRel = 0, s_fvUv = 0, s_fvRings = 0;
float s_fvLast[8] = {};   // values of the last rejected candidate (p00, p11, w3, rel0[0], vp0[0], rel0[3], uv0[0], expected)
// Diagnostic (StereoPosDiag=2): the whole per-view block (96 registers) next to the game's and the head's view
// matrix, a few times while the fake head is turned: which registers still carry the GAME's orientation?
void DiagViewBlock(const float* blk, size_t rowsLeft, const ViewRows& v) {
    static uint64_t n = 0; static int dumps = 0;
    if ((g_posDiag != 2 && g_posDiag != 4) || dumps >= 3 || fabsf(v.cam[0]) + fabsf(v.cam[2]) < 4.0f) return;
    float yawDiff = fabsf(g_lastGameM[0] - g_lastHeadM[0]) + fabsf(g_lastGameM[2] - g_lastHeadM[2]);
    if (++n % 40 != 0 || (g_posDiag == 2 && yawDiff < 0.25f)) return;
    dumps++;
    char b[1400]; int u = snprintf(b, sizeof(b), "viewblock %d: GAME view", dumps);
    for (int i = 0; i < 12; ++i) u += snprintf(b + u, sizeof(b) - u, "%s%.5g", (i % 3) ? " " : " | ", g_lastGameM[i]);
    u += snprintf(b + u, sizeof(b) - u, "  HEAD view");
    for (int i = 0; i < 12; ++i) u += snprintf(b + u, sizeof(b) - u, "%s%.5g", (i % 3) ? " " : " | ", g_lastHeadM[i]);
    LOGI("%s", b);
    size_t rows = rowsLeft < 96 ? rowsLeft : 96;
    for (size_t r = 0; r < rows; r += 6) {
        u = snprintf(b, sizeof(b), "viewblock %d c%02zu:", dumps, r);
        for (size_t k = r; k < r + 6 && k < rows; ++k) u += snprintf(b + u, sizeof(b) - u, " | %.6g %.6g %.6g %.6g", blk[k * 4], blk[k * 4 + 1], blk[k * 4 + 2], blk[k * 4 + 3]);
        LOGI("%s", b);
    }
}
bool FindView(const std::vector<uint8_t>& d, UINT W, UINT H, ViewRows& v, bool knownOnly = false) {
    const float* f = reinterpret_cast<const float*>(d.data());
    size_t n = d.size() / 16;
    s_fvRings++;
    for (size_t c = 20; c + 58 < n; ++c) {
        const float* c20 = f + c * 4;
        if (c20[0] != float(W) || c20[1] != float(H) || !Close(c20[2], 1.0f / W) || !Close(c20[3], 1.0f / H)) continue;
        s_fvC20++;
        const float* c19 = c20 - 4;
        if (!(c19[0] > 0.0f && c19[0] < 2.0f && c19[1] > 100.0f && c19[3] > 0.2f && c19[3] < 2.5f)) { s_fvC19++; continue; }
        const float* blk = c20 - 80;   // c0
        if (c < 20 || (c - 20) + 78 > n) continue;
        memcpy(v.vp0, blk + 0, 16); memcpy(v.vp1, blk + 4, 16); memcpy(v.vp3, blk + 12, 16); memcpy(v.vp, blk, 64); memcpy(v.cam, blk + 18 * 4, 12);
        memcpy(v.uv0, blk + 54 * 4, 16); memcpy(v.uv1, blk + 55 * 4, 16); memcpy(v.rel0, blk + 74 * 4, 16);
        v.p00 = sqrtf(v.vp0[0] * v.vp0[0] + v.vp0[1] * v.vp0[1] + v.vp0[2] * v.vp0[2]);
        v.p11 = sqrtf(v.vp1[0] * v.vp1[0] + v.vp1[1] * v.vp1[1] + v.vp1[2] * v.vp1[2]);
        float w3 = sqrtf(v.vp3[0] * v.vp3[0] + v.vp3[1] * v.vp3[1] + v.vp3[2] * v.vp3[2]);
        float vals[8] = { v.p00, v.p11, w3, v.rel0[0], v.vp0[0], v.rel0[3], v.uv0[0], 0.5f * (v.vp0[0] + v.vp3[0]) };
        // a real perspective camera (loading / title screens leave zero or degenerate blocks)
        if (!(v.p00 > 0.05f && v.p00 < 50.0f && v.p11 > 0.05f && v.p11 < 50.0f)) { s_fvP++; memcpy(s_fvLast, vals, 32); continue; }
        if (!(w3 > 0.5f && w3 < 2.0f)) { s_fvW3++; memcpy(s_fvLast, vals, 32); continue; }
        // sanity: VPrel x-row has the same xyz as VP and no translation; UV row = 0.5 (row0 + row3)
        if (!Close(v.rel0[0], v.vp0[0]) || !Close(v.rel0[2], v.vp0[2]) || fabsf(v.rel0[3]) > 1e-3f) { s_fvRel++; memcpy(s_fvLast, vals, 32); continue; }
        // head-tracked: the main camera is at a position we gave it -> no further checks needed
        // AND its x/y rows have the scale of the frustum we set (other blocks share the position: e.g. one whose
        // c0-c3 is a pure rotation, |rows| = 1 - patching that one moves nothing, tests 041-048)
        if (HeadTrackedMode()) {
            float ex = 0, ey = 0;
            if (HeadKnownPosition(v.cam, &ex, &ey)) {
                if ((fabsf(v.p00 - ex) <= 0.03f * ex || g_d12Test == 4) && fabsf(v.p11 - ey) <= 0.03f * ey) { s_fvHead++; v.ok = true; DiagViewBlock(f + (c - 20) * 4, n - (c - 20), v); return true; }
                s_fvHeadScale++; s_fvLast[0] = v.p00; s_fvLast[1] = v.p11; s_fvLast[2] = ex; s_fvLast[3] = ey;
                continue;
            }
        }
        if (knownOnly) continue;   // first pass: only the camera whose position the head tracking set
        // (TAA jitter enters the VP and UV rows slightly differently: loose tolerance; xyz of x-row only)
        { float ex = 0.5f * (v.vp0[0] + v.vp3[0]), ez = 0.5f * (v.vp0[2] + v.vp3[2]);
          if (fabsf(v.uv0[0] - ex) > 3e-3f * (1.0f + fabsf(ex)) || fabsf(v.uv0[2] - ez) > 3e-3f * (1.0f + fabsf(ez))) {
              s_fvUv++; memcpy(s_fvLast, vals, 32);
              static int dumps = 0;
              if (c19[3] > 1.2f && dumps < 4) {   // a wide (headset) FOV camera rejected by the UV check: show its rows
                  ++dumps;
                  auto R = [&](int k) { const float* q = blk + k * 4; return std::string(std::to_string(q[0]) + " " + std::to_string(q[1]) + " " + std::to_string(q[2]) + " " + std::to_string(q[3])); };
                  LOGI("view search: wide-FOV candidate rejected by UV check: c19 %s | c0 %s | c1 %s | c3 %s | c54 %s | c55 %s | c74 %s",
                       R(19).c_str(), R(0).c_str(), R(1).c_str(), R(3).c_str(), R(54).c_str(), R(55).c_str(), R(74).c_str());
              }
              continue; } }
        v.ok = true;
        return true;
    }
    return false;
}

// Row transform from the rendered (left) frustum to the other eye: new = A*row + B*W + C*e4 per axis, where W is
// the depth row of the same family (VP: c3; camera-relative: c3 with w = 0) and e4 = (0,0,0,1).
// Frustum tangents are positive: x_ndc in [-l, r], y_ndc in [-d, u]. o = other eye's position in the rendered view
// space (game units, x right, y up).
struct EyeXf { float Ax, Bx, Cx, Ay, By, Cy; };
EyeXf MakeXf(const float g[4], const float e[4], float ox, float oy) {   // g/e = l, r, d, u
    float sxg = 2.0f / (g[0] + g[1]), kxg = (g[1] - g[0]) / (g[0] + g[1]);
    float sxe = 2.0f / (e[0] + e[1]), kxe = (e[1] - e[0]) / (e[0] + e[1]);
    float syg = 2.0f / (g[2] + g[3]), kyg = (g[3] - g[2]) / (g[2] + g[3]);
    float sye = 2.0f / (e[2] + e[3]), kye = (e[3] - e[2]) / (e[2] + e[3]);
    EyeXf x;
    x.Ax = sxe / sxg; x.Bx = x.Ax * kxg - kxe; x.Cx = -sxe * ox;
    x.Ay = sye / syg; x.By = x.Ay * kyg - kye; x.Cy = -sye * oy;
    return x;
}
bool Match3(const float* r, const float* k) {
    if (fabsf(r[0]) + fabsf(r[1]) + fabsf(r[2]) < 1e-3f) return false;   // never touch zero / near-zero rows
    return Close(r[0], k[0]) && Close(r[1], k[1]) && Close(r[2], k[2]);
}
bool Finite(const EyeXf& x) { return std::isfinite(x.Ax) && std::isfinite(x.Bx) && std::isfinite(x.Cx) && std::isfinite(x.Ay) && std::isfinite(x.By) && std::isfinite(x.Cy) && fabsf(x.Ax) < 10 && fabsf(x.Ay) < 10; }
// World*ViewProj matrices in per-object blocks: G = VP * W (W affine), rows g_i = vp_i * W. Most objects are drawn
// with such a precomputed matrix (and the previous frame's, for motion vectors), not with the per-view rows.
// Test (well conditioned, no inverse of the reverse-Z projection): solve W's 3x3 part R and translation t from the
// x, y and w rows (their xyz parts are the scaled camera axes), then the depth row must agree.
struct VpBasis { double inv[9]; bool ok = false; };   // inverse of A = [vp0.xyz; vp1.xyz; vp3.xyz]
VpBasis MakeBasis(const float vp[16]) {
    VpBasis b; const float* r0 = vp, *r1 = vp + 4, *r3 = vp + 12;
    double a[9] = { r0[0], r0[1], r0[2], r1[0], r1[1], r1[2], r3[0], r3[1], r3[2] };
    double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
    if (fabs(det) < 1e-6) return b;
    double id = 1.0 / det;
    b.inv[0] = (a[4] * a[8] - a[5] * a[7]) * id; b.inv[1] = (a[2] * a[7] - a[1] * a[8]) * id; b.inv[2] = (a[1] * a[5] - a[2] * a[4]) * id;
    b.inv[3] = (a[5] * a[6] - a[3] * a[8]) * id; b.inv[4] = (a[0] * a[8] - a[2] * a[6]) * id; b.inv[5] = (a[2] * a[3] - a[0] * a[5]) * id;
    b.inv[6] = (a[3] * a[7] - a[4] * a[6]) * id; b.inv[7] = (a[1] * a[6] - a[0] * a[7]) * id; b.inv[8] = (a[0] * a[4] - a[1] * a[3]) * id;
    b.ok = true; return b;
}
// capture log: how "object-like" the accepted groups' world matrices are (false positives should stand out)
struct GroupOdd { int odd = 0; double worstSkew = 0, minScale = 1e30, maxScale = 0, maxT = 0; char note[420]; size_t noteLen = 0; int noted = 0; };
GroupOdd g_odd; bool g_oddOn = false; double g_lastSkew = 0, g_lastSmin = 0, g_lastSmax = 0, g_lastT = 0;
double g_lastR[9] = {}, g_lastTv[3] = {};
// capture log: object matrices (W of G = VP * W) seen in recent frames -> groups that are new, and ones that vanished
std::unordered_map<uint64_t, uint32_t> g_wSeen; uint32_t g_wFrame = 0; int g_wNovel = 0; char g_wNote[900]; size_t g_wNoteLen = 0; int g_wNoted = 0;
uint64_t HashW() { uint64_t h = 1469598103934665603ull; auto mix = [&](long long q) { h ^= uint64_t(q); h *= 1099511628211ull; };
    for (int i = 0; i < 9; ++i) mix(llround(g_lastR[i] * 500.0)); for (int i = 0; i < 3; ++i) mix(llround(g_lastTv[i] * 20.0)); return h; }
bool IsUvMatrix(const VpBasis& b, const float* u0, const float* u1, const float* w);
bool IsWorldViewProj(const float vp[16], const VpBasis& b, const float* g0, const float* g1, const float* g2, const float* g3) {
    const float* v2 = vp + 8;
    // cheap reject: the depth row of a reverse-Z, far-plane-at-distance projection is tiny in xyz and ~near in w
    float lim = 50.0f * (fabsf(v2[0]) + fabsf(v2[1]) + fabsf(v2[2])) + 1e-6f;
    if (fabsf(g2[0]) > lim || fabsf(g2[1]) > lim || fabsf(g2[2]) > lim) return false;
    if (g_oldShortcut && fabsf(g2[3] - v2[3]) > 0.5f * fabsf(v2[3]) + 1e-4f) return false;   // test switch: 0.9.23 behaviour
    // (No shortcut on the depth row's w: it is v2.xyz . t + v2.w, and with a finite far plane v2.xyz is ~1e-4 -
    //  times world coordinates of thousands that is as large as v2.w itself. A "within 50 % of v2.w" shortcut
    //  here threw out the matrices of most objects depending on where the camera stood and looked: buildings,
    //  people and furniture had no parallax at all in the right eye, 0.9.23 and earlier. The exact test on w
    //  comes first below and is just as cheap.)
    {   double dw0 = double(g0[3]) - vp[3], dw1 = double(g1[3]) - vp[7], dw3 = double(g3[3]) - vp[15];
        double t0 = b.inv[0] * dw0 + b.inv[1] * dw1 + b.inv[2] * dw3, t1 = b.inv[3] * dw0 + b.inv[4] * dw1 + b.inv[5] * dw3, t2 = b.inv[6] * dw0 + b.inv[7] * dw1 + b.inv[8] * dw3;
        double ew0 = v2[0] * t0 + v2[1] * t1 + v2[2] * t2 + v2[3];
        if (!(fabs(ew0 - g2[3]) <= 2e-4 * fabs(v2[3]) + 1e-6)) return false; }
    if (!(fabsf(g3[0]) + fabsf(g3[1]) + fabsf(g3[2]) > 1e-3f)) return false;
    // R = A^-1 * B, B = [g0.xyz; g1.xyz; g3.xyz];  t = A^-1 * (g_i.w - vp_i.w)
    double B[9] = { g0[0], g0[1], g0[2], g1[0], g1[1], g1[2], g3[0], g3[1], g3[2] };
    double R[9], t[3], dw[3] = { double(g0[3]) - vp[3], double(g1[3]) - vp[7], double(g3[3]) - vp[15] };
    double maxR = 0;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) { R[r * 3 + c] = b.inv[r * 3] * B[c] + b.inv[r * 3 + 1] * B[3 + c] + b.inv[r * 3 + 2] * B[6 + c]; maxR = std::max(maxR, fabs(R[r * 3 + c])); }
        t[r] = b.inv[r * 3] * dw[0] + b.inv[r * 3 + 1] * dw[1] + b.inv[r * 3 + 2] * dw[2];
    }
    if (!(maxR > 1e-4 && maxR < 1e4) || !std::isfinite(t[0] + t[1] + t[2])) return false;
    // depth row: g2.xyz = vp2.xyz * R, g2.w = vp2.xyz . t + vp2.w
    double scale = (fabs(v2[0]) + fabs(v2[1]) + fabs(v2[2])) * maxR;
    for (int c = 0; c < 3; ++c) {
        double e = v2[0] * R[c] + v2[1] * R[3 + c] + v2[2] * R[6 + c];
        if (fabs(e - g2[c]) > 2e-3 * scale + 1e-9) return false;
    }
    double ew = v2[0] * t[0] + v2[1] * t[1] + v2[2] * t[2] + v2[3];
    if (fabs(ew - g2[3]) > 2e-4 * fabs(v2[3]) + 1e-6) return false;
    // R must be a sane object transform (not degenerate)
    double det = R[0] * (R[4] * R[8] - R[5] * R[7]) - R[1] * (R[3] * R[8] - R[5] * R[6]) + R[2] * (R[3] * R[7] - R[4] * R[6]);
    if (!(fabs(det) > 1e-9)) return false;
    {   // An object's matrix is rotation x scale: its rows or its columns are perpendicular. Other cameras'
        // projections (reflection / shadow views) and chance row combinations also satisfy the depth-row test;
        // patched, they took the ground's parallax away and hung the GPU (tests 168-170). The only skewed
        // matrices that belong here are the world->UV ones.
        auto skew = [&](bool cols) { double m = 0;
            for (int i = 0; i < 3; ++i) for (int j = i + 1; j < 3; ++j) { double d = 0, li = 0, lj = 0;
                for (int k = 0; k < 3; ++k) { double a = cols ? R[k * 3 + i] : R[i * 3 + k], c = cols ? R[k * 3 + j] : R[j * 3 + k]; d += a * c; li += a * a; lj += c * c; }
                d = fabs(d) / (sqrt(li * lj) + 1e-30); if (d > m) m = d; }
            return m; };
        if (skew(false) > 0.02 && skew(true) > 0.02 && !IsUvMatrix(b, g0, g1, g3)) return false;
    }
    if (g_oddOn && fabs(det) > 1e-9) {   // columns of R: lengths (scale) and how far from perpendicular
        double c[3][3] = { { R[0], R[3], R[6] }, { R[1], R[4], R[7] }, { R[2], R[5], R[8] } }, l[3];
        for (int i = 0; i < 3; ++i) l[i] = sqrt(c[i][0] * c[i][0] + c[i][1] * c[i][1] + c[i][2] * c[i][2]);
        double sk = 0; for (int i = 0; i < 3; ++i) for (int j = i + 1; j < 3; ++j) { double d = fabs(c[i][0] * c[j][0] + c[i][1] * c[j][1] + c[i][2] * c[j][2]) / (l[i] * l[j] + 1e-30); if (d > sk) sk = d; }
        memcpy(g_lastR, R, sizeof(R)); memcpy(g_lastTv, t, sizeof(t));
        g_lastSkew = sk; g_lastSmin = std::min(l[0], std::min(l[1], l[2])); g_lastSmax = std::max(l[0], std::max(l[1], l[2])); g_lastT = fabs(t[0]) + fabs(t[1]) + fabs(t[2]);
    }
    return fabs(det) > 1e-9;
}
// rows u0 = 0.5 (x' + w'), u1 = 0.5 (w' - y'), w' of a camera VP' = VP * M with M rigid: A^-1 [2u0 - w'; w' - 2u1; w'] is a rotation
bool IsUvMatrix(const VpBasis& b, const float* u0, const float* u1, const float* w) {
    if (!b.ok) return false;
    double B[9]; for (int c = 0; c < 3; ++c) { B[c] = 2.0 * u0[c] - w[c]; B[3 + c] = double(w[c]) - 2.0 * u1[c]; B[6 + c] = w[c]; }
    double R[9];
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) R[r * 3 + c] = b.inv[r * 3] * B[c] + b.inv[r * 3 + 1] * B[3 + c] + b.inv[r * 3 + 2] * B[6 + c];
    for (int i = 0; i < 3; ++i) {
        double l = R[i * 3] * R[i * 3] + R[i * 3 + 1] * R[i * 3 + 1] + R[i * 3 + 2] * R[i * 3 + 2];
        if (fabs(l - 1.0) > 6e-3) return false;
        for (int j = i + 1; j < 3; ++j) if (fabs(R[i * 3] * R[j * 3] + R[i * 3 + 1] * R[j * 3 + 1] + R[i * 3 + 2] * R[j * 3 + 2]) > 4e-3) return false;
    }
    return true;
}
uint64_t s_testRows = 0, s_testRings = 0;
ID3D11Query* g_evt = nullptr;
uint64_t s_skipStale = 0, s_gpuWaitTimeout = 0; double s_gpuWaitMs = 0;
double s_patchMs = 0, s_uploadMs = 0, s_execMs = 0;
int g_cleanEye = 0;            // which eye texture holds the picture without UI that goes back into F at frame start
bool g_afrWas = false;          // the last shown frame was an alternate-eye frame
uint64_t s_afr[2] = {0, 0};   // alternate-eye rendering: frames shown per eye   // parts of the right-eye pass (CPU side)
uint64_t s_groups = 0, s_groupsT = 0, s_groupsUv = 0;
float g_prevVp[16] = {}; bool g_prevVpOk = false;
float g_prevCam[3] = {}; bool g_prevCamOk = false;
float g_patchD[3] = {};   // other eye minus rendered eye, world units (set before Patch)
uint64_t s_posInv = 0, s_posView = 0, s_posCam = 0, s_relKept = 0;   // last frame's VP: previous-frame World*ViewProj (motion vectors)
// Diagnostic (config StereoPosDiag): where do the frame's constants still hold the GAME's camera position (before
// the head pose)? Anything built from it ignores head movement (ground shadows "attached to the headset").
uint64_t g_diagSeqNow = 0;
bool g_diagFrame = false; float g_diagG[3] = {}; int g_diagLogs = 0; uint64_t s_diagG = 0, s_diagDelta = 0, s_diagH = 0;
void DiagScan(const Snap& src, const ViewRows& v, int ringNo) {
    const float* f = reinterpret_cast<const float*>(src->data()); size_t nf = src->size() / 4;
    const int ringsReq = g_ringsReq.load();
    if (g_posDiag == 5 || ringsReq == 1) {   // write every ring of one frame to rings.bin for offline analysis (StereoPosDiag = 5: head away from the game camera; debug capture: any frame)
        static uint64_t frameOf = 0; static int state = 0; static FILE* fp = nullptr; static uint64_t fno = 0; static int lastReq = 0;
        if (ringsReq == 1 && lastReq != 1 && state != 1) state = 0;     // a new request re-arms it
        lastReq = ringsReq;
        fno = g_diagSeqNow;
        if (ringsReq != 1) { float dx = v.cam[0] - g_diagG[0], dy = v.cam[1] - g_diagG[1], dz = v.cam[2] - g_diagG[2]; if (dx * dx + dy * dy + dz * dz < 0.09f) return; }
        if (state == 0 && ringNo == 0) {
            fp = _wfopen(((ringsReq == 1 ? DumpBase() : ModDir() + L"\\") + L"rings.bin").c_str(), L"wb"); if (!fp) { state = 2; if (ringsReq == 1) g_ringsReq = 2; return; }
            state = 1; frameOf = fno;
            float hdr[64] = {}; memcpy(hdr, v.vp, 64); memcpy(hdr + 16, v.cam, 12); memcpy(hdr + 20, g_diagG, 12); memcpy(hdr + 24, g_lastGameM, 48); memcpy(hdr + 36, g_lastHeadM, 48);
            fwrite("WWMRINGS", 1, 8, fp); fwrite(hdr, 4, 64, fp);
        }
        if (state == 1 && fno == frameOf) { uint32_t h[2] = { (uint32_t)ringNo, (uint32_t)src->size() }; fwrite(h, 4, 2, fp); fwrite(src->data(), 1, src->size(), fp); }
        else if (state == 1) { fclose(fp); fp = nullptr; state = 2; if (ringsReq == 1) g_ringsReq = 2; LOGI("posdiag: rings of one frame written to rings.bin"); }
        return;
    }
    if (g_posDiag == 4) {   // foliage: per-batch camera-relative matrices (ViewRotationProjTex / LastViewRotationProjTex)
        static int logs = 0; static uint64_t calls = 0;
        if (logs >= 10 || fabsf(v.cam[0]) + fabsf(v.cam[2]) < 4.0f) return;
        { float dx = v.cam[0] - g_diagG[0], dy = v.cam[1] - g_diagG[1], dz = v.cam[2] - g_diagG[2]; if (dx * dx + dy * dy + dz * dz < 0.09f) return; }   // only with the head away from the game camera
        if (logs == 0) { char b[400]; int u = snprintf(b, sizeof(b), "foliage: GAME view"); for (int i = 0; i < 12; ++i) u += snprintf(b + u, sizeof(b) - u, "%s%.5g", (i % 3) ? " " : " | ", g_lastGameM[i]); u += snprintf(b + u, sizeof(b) - u, "  HEAD view"); for (int i = 0; i < 12; ++i) u += snprintf(b + u, sizeof(b) - u, "%s%.5g", (i % 3) ? " " : " | ", g_lastHeadM[i]); LOGI("%s", b); }
        calls++;
        size_t rows = nf / 4;
        for (size_t B = 0; B + 52 <= rows && logs < 10; B += 16) {   // constant-buffer windows start at multiples of 16 registers
            const float* fc = f + (B + 49) * 4; const float* lc = f + (B + 50) * 4;   // FoliageCenter / LastFoliageCenter
            if (fabsf(fc[0] - v.cam[0]) > 300.f || fabsf(fc[2] - v.cam[2]) > 300.f || fabsf(fc[1] - v.cam[1]) > 300.f) continue;
            if (fabsf(fc[0] - lc[0]) + fabsf(fc[1] - lc[1]) + fabsf(fc[2] - lc[2]) > 8.f) continue;
            const float* m0 = f + (B + 40) * 4;
            if (fabsf(m0[12]) + fabsf(m0[13]) + fabsf(m0[14]) < 0.2f) continue;   // needs a matrix at rows 40-43
            logs++;
            char b[1500]; int u = snprintf(b, sizeof(b), "foliage %d ring %d base %zu: cam %.4f %.4f %.4f game %.4f %.4f %.4f | vp0 %.5f %.5f %.5f %.3f | vp1 %.5f %.5f %.5f %.3f | vp3 %.5f %.5f %.5f %.3f || rows 40-51:", logs, ringNo, B,
                v.cam[0], v.cam[1], v.cam[2], g_diagG[0], g_diagG[1], g_diagG[2], v.vp0[0], v.vp0[1], v.vp0[2], v.vp0[3], v.vp1[0], v.vp1[1], v.vp1[2], v.vp1[3], v.vp3[0], v.vp3[1], v.vp3[2], v.vp3[3]);
            for (size_t k = 0; k < 12; ++k) u += snprintf(b + u, sizeof(b) - u, " | %.6g %.6g %.6g %.6g", m0[k * 4], m0[k * 4 + 1], m0[k * 4 + 2], m0[k * 4 + 3]);
            LOGI("%s", b);
        }
        return;
    }
    if (g_posDiag == 3) {   // orientation: which constants still hold the GAME's camera axes (before the head pose)?
        static int logs = 0; static uint64_t hitsG = 0, hitsH = 0;
        float ga[6][3], ha[6][3];
        for (int a = 0; a < 3; ++a) for (int k = 0; k < 3; ++k) { ga[a][k] = g_lastGameM[a * 3 + k]; ga[3 + a][k] = g_lastGameM[k * 3 + a]; ha[a][k] = g_lastHeadM[a * 3 + k]; ha[3 + a][k] = g_lastHeadM[k * 3 + a]; }
        float yawDiff = fabsf(ga[0][0] - ha[0][0]) + fabsf(ga[0][2] - ha[0][2]) + fabsf(ga[3][0] - ha[3][0]) + fabsf(ga[3][2] - ha[3][2]);
        if (yawDiff < 0.2f) return;
        for (size_t j = 0; j + 3 <= nf; ++j) {
            float l = sqrtf(f[j] * f[j] + f[j + 1] * f[j + 1] + f[j + 2] * f[j + 2]);
            if (!(l > 0.05f && l < 1e5f)) continue;
            float u[3] = { f[j] / l, f[j + 1] / l, f[j + 2] / l };
            for (int a = 0; a < 6; ++a) {
                float dg = u[0] * ga[a][0] + u[1] * ga[a][1] + u[2] * ga[a][2], dh = u[0] * ha[a][0] + u[1] * ha[a][1] + u[2] * ha[a][2];
                if (fabsf(dh) > 0.99995f) { hitsH++; break; }
                if (fabsf(dg) > 0.99995f && fabsf(dh) < 0.995f) {
                    hitsG++;
                    if (logs < 60) { logs++;
                        size_t r0 = (j / 4) >= 2 ? (j / 4) - 2 : 0; const float* q = f + r0 * 4; size_t left = nf - r0 * 4;
                        char b[900]; int w = snprintf(b, sizeof(b), "oridiag: GAME axis %d (len %.4g) at ring %d size %zu float %zu (row %zu col %zu) [game hits %llu, head hits %llu], rows from %zu:", a, l, ringNo, nf / 4, j, j / 4, j % 4, (unsigned long long)hitsG, (unsigned long long)hitsH, r0);
                        for (size_t k = 0; k < 28 && k < left && w < 860; ++k) w += snprintf(b + w, sizeof(b) - w, "%s%.5g", (k % 4) ? " " : " | ", q[k]);
                        LOGI("%s", b); }
                    break;
                }
            }
        }
        static uint64_t n = 0; if (++n % 40 == 0) LOGI("oridiag: totals game-axis hits %llu, head-axis hits %llu", (unsigned long long)hitsG, (unsigned long long)hitsH);
        return;
    }
    float dl[3] = { v.cam[0] - g_diagG[0], v.cam[1] - g_diagG[1], v.cam[2] - g_diagG[2] };
    float dlen = sqrtf(dl[0] * dl[0] + dl[1] * dl[1] + dl[2] * dl[2]);
    if (dlen < 0.02f) return;
    float tol = dlen * 0.2f;
    for (size_t j = 0; j + 3 <= nf; ++j) {
        int kind = 0;
        if (fabsf(f[j] - g_diagG[0]) < tol && fabsf(f[j + 1] - g_diagG[1]) < tol && fabsf(f[j + 2] - g_diagG[2]) < tol) { kind = 1; s_diagG++; }
        else if (fabsf(f[j] - v.cam[0]) < tol && fabsf(f[j + 1] - v.cam[1]) < tol && fabsf(f[j + 2] - v.cam[2]) < tol) { s_diagH++; }
        else if ((fabsf(f[j] - dl[0]) < tol * 0.2f && fabsf(f[j + 1] - dl[1]) < tol * 0.2f && fabsf(f[j + 2] - dl[2]) < tol * 0.2f) ||
                 (fabsf(f[j] + dl[0]) < tol * 0.2f && fabsf(f[j + 1] + dl[1]) < tol * 0.2f && fabsf(f[j + 2] + dl[2]) < tol * 0.2f)) { kind = 2; s_diagDelta++; }
        if (kind && g_diagLogs < 40) {
            g_diagLogs++;
            size_t r0 = (j / 4) >= 3 ? (j / 4) - 3 : 0; const float* q = f + r0 * 4; size_t left = nf - r0 * 4;
            char b[900]; int u = snprintf(b, sizeof(b), "posdiag: %s at ring %d float %zu (row %zu col %zu), rows from %zu:", kind == 1 ? "GAME position" : "head offset", ringNo, j, j / 4, j % 4, r0);
            for (size_t k = 0; k < 32 && k < left && u < 860; ++k) u += snprintf(b + u, sizeof(b) - u, "%s%.5g", (k % 4) ? " " : " | ", q[k]);
            LOGI("%s", b);
        }
    }
}
uint64_t s_fam[8] = {};   // capture log: single rows patched per family (VP x, VP y, UV x, UV y; +4 = camera-relative)
void PatchRows(float* f, size_t n, const ViewRows& v, const EyeXf& x, uint64_t& rows);
Snap Patch(const Snap& src, const ViewRows& v, const EyeXf& x, uint64_t& rows) {
    auto out = std::make_shared<std::vector<uint8_t>>(*src);
    PatchRows(reinterpret_cast<float*>(out->data()), out->size() / 16, v, x, rows);
    return out;
}
// The same on n rows of 16 bytes in place. Safe to run on several threads at once for different memory as long as
// g_oddOn is off (the statistics counters are then only approximately right).
// Per-thread counts of what PatchRows did (which rule changed how many rows): the per-frame "signature" for finding
// the frames in which the right eye's constants come out differently (dx12_bridge.cpp, d12sig.now).
thread_local uint32_t t_sig[16] = {};
void PatchRows(float* f, size_t n, const ViewRows& v, const EyeXf& x, uint64_t& rows) {
    const float* W = v.vp3;
    std::vector<uint8_t> done(n, 0);
    const bool relPure = !g_blockRel && g_relPure && g_patchPos && (g_patchD[0] != 0.0f || g_patchD[1] != 0.0f || g_patchD[2] != 0.0f) && fabsf(v.cam[0]) + fabsf(v.cam[1]) + fabsf(v.cam[2]) > 2.0f;
    // Camera-relative light (shadow) matrices: three mutually orthogonal rows of small scale (an orthographic light
    // projection: 1/extent) with a small translation, followed by (0, 0, 0, 1). The shaders feed them positions
    // RELATIVE TO THE CAMERA (reconstructed from depth, or skinned characters); the eye lives in the camera position,
    // so for the other eye the same world point has a relative position smaller by D and the translation must
    // grow by n.D - else every shadow lookup lands D (one eye separation, 7 cm) beside the right place: the
    // character's own shadow appeared next to him and on his back in the right eye only (test 247: not in the
    // game's own right-eye render, not in alternate-eye mode, not with the left eye's constants).
    // World-space light matrices (translation = -n.camera + something in 0..1) are the same for both eyes: left.
    if (g_d12Test != 12 && g_patchPos && (g_patchD[0] != 0.0f || g_patchD[1] != 0.0f || g_patchD[2] != 0.0f)) {
        const double sgn = g_d12Test == 13 ? -1.0 : 1.0;
        for (size_t i = 0; i + 4 <= n; ++i) {
            const float* e = f + (i + 3) * 4; if (e[3] != 1.0f || e[0] != 0.0f || e[1] != 0.0f || e[2] != 0.0f) continue;
            float* r[3] = { f + i * 4, f + (i + 1) * 4, f + (i + 2) * 4 }; double l[3]; bool ok = true, world = true, amb = true;
            for (int k = 0; k < 3 && ok; ++k) {
                l[k] = sqrt(double(r[k][0]) * r[k][0] + double(r[k][1]) * r[k][1] + double(r[k][2]) * r[k][2]);
                if (!(l[k] > 1e-6 && l[k] < 0.5) || !(fabsf(r[k][3]) <= 8.0f)) { ok = false; break; }
                const double nc = double(r[k][0]) * v.cam[0] + double(r[k][1]) * v.cam[1] + double(r[k][2]) * v.cam[2];
                if (fabs(nc + r[k][3]) > 4.0) world = false;
                if (fabs(nc) > 4.0) amb = false;
            }
            if (!ok || world || amb) continue;
            auto dot = [&](int a, int b) { return double(r[a][0]) * r[b][0] + double(r[a][1]) * r[b][1] + double(r[a][2]) * r[b][2]; };
            if (fabs(dot(0, 1)) > 0.02 * l[0] * l[1] || fabs(dot(0, 2)) > 0.02 * l[0] * l[2] || fabs(dot(1, 2)) > 0.02 * l[1] * l[2]) continue;
            for (int k = 0; k < 3; ++k) { r[k][3] = float(double(r[k][3]) + sgn * (double(r[k][0]) * g_patchD[0] + double(r[k][1]) * g_patchD[1] + double(r[k][2]) * g_patchD[2])); done[i + k] = 1; }
            done[i + 3] = 1; g_lightRelRows++; rows += 3; i += 3;
        }
    }
    if (g_stereoGroups) {
        VpBasis b = MakeBasis(v.vp), bp = g_prevVpOk ? MakeBasis(g_prevVp) : VpBasis{};
        if (b.ok) for (size_t i = 0; i + 4 <= n; ++i) {
            float* g[4] = { f + i * 4, f + (i + 1) * 4, f + (i + 2) * 4, f + (i + 3) * 4 };
            bool cur = IsWorldViewProj(v.vp, b, g[0], g[1], g[2], g[3]);
            bool prev = !cur && bp.ok && IsWorldViewProj(g_prevVp, bp, g[0], g[1], g[2], g[3]);
            if (!cur && !prev) continue;
            // Camera-relative matrices (x, y and w rows without translation: the relative VP c74-c77 and its UV
            // form, of this frame's camera or another one's) also pass as "VP * translate(-camera)". They are
            // not object matrices: the eye lives in the camera position (see the position patch), their rows are
            // handled one by one further down. (Until 0.9.23 a faulty shortcut kept them - and most real
            // objects - out of here; with the shortcut gone and these patched as groups the ground lost its
            // parallax, the right eye went soft and the GPU hung twice, tests 168/169.)
            if (fabsf(g[0][3]) < 1e-5f && fabsf(g[1][3]) < 1e-5f && fabsf(g[3][3]) < 1e-5f) { (s_relKept++, t_sig[0]++); continue; }
            // The camera-relative view-projection itself (4x4, x/y/w rows = the VP's with w = 0) passes the test as
            // "VP * translation by the camera position". It is the same for both eyes when the camera position
            // constant carries the eye (position patch): shifting it too moved all camera-relative geometry twice
            // (grass, clover, stones: -43 px against the engine's own -21 px, ground-truth tests 095/096).
            if (relPure && fabsf(g[0][3]) < 1e-5f && fabsf(g[1][3]) < 1e-5f && fabsf(g[3][3]) < 1e-5f) {
                const float* ref = cur ? v.vp : g_prevVp;
                if (Match3(g[0], ref) && Match3(g[1], ref + 4) && Match3(g[3], ref + 12)) { for (int k = 0; k < 4; ++k) done[i + k] = 1; (s_relKept++, t_sig[0]++); i += 3; continue; }
            }
            if (g_oddOn) {   // is this object matrix one we have seen in the last frames (under the current or the previous camera)?
                uint64_t h1 = 0, h2 = 0; bool k1 = false, k2 = false;
                if (IsWorldViewProj(v.vp, b, g[0], g[1], g[2], g[3])) { h1 = HashW(); auto it = g_wSeen.find(h1); k1 = it != g_wSeen.end() && g_wFrame - it->second <= 40; }
                double R1[9], T1[3]; memcpy(R1, g_lastR, sizeof(R1)); memcpy(T1, g_lastTv, sizeof(T1));
                if (bp.ok && IsWorldViewProj(g_prevVp, bp, g[0], g[1], g[2], g[3])) { h2 = HashW(); auto it = g_wSeen.find(h2); k2 = it != g_wSeen.end() && g_wFrame - it->second <= 40; }
                if (h1) g_wSeen[h1] = g_wFrame; if (h2) g_wSeen[h2] = g_wFrame;
                if (!k1 && !k2) { g_wNovel++;
                    if (g_wNoted < 5 && g_wNoteLen < sizeof(g_wNote) - 170) { g_wNoted++;
                        g_wNoteLen += snprintf(g_wNote + g_wNoteLen, sizeof(g_wNote) - g_wNoteLen, " [row %zu %s W %.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f t %.2f %.2f %.2f g3 %.4g %.4g %.4g %.4g]", i, cur ? "cur" : "prev",
                                               R1[0], R1[1], R1[2], R1[3], R1[4], R1[5], R1[6], R1[7], R1[8], T1[0], T1[1], T1[2], g[3][0], g[3][1], g[3][2], g[3][3]); } }
                IsWorldViewProj(cur ? v.vp : g_prevVp, cur ? b : bp, g[0], g[1], g[2], g[3]);   // restore the "last" values for the code below
            }
            if (g_oddOn) {
                bool odd = g_lastSkew > 0.02 || g_lastSmin < 1e-3 || g_lastSmax > 1e3 || g_lastSmax > 50 * g_lastSmin;
                if (g_lastSkew > g_odd.worstSkew) g_odd.worstSkew = g_lastSkew;
                if (g_lastSmin < g_odd.minScale) g_odd.minScale = g_lastSmin;
                if (g_lastSmax > g_odd.maxScale) g_odd.maxScale = g_lastSmax;
                if (g_lastT > g_odd.maxT) g_odd.maxT = g_lastT;
                if (odd) { g_odd.odd++;
                    if (g_odd.noted < 3 && g_odd.noteLen < sizeof(g_odd.note) - 130) { g_odd.noted++;
                        g_odd.noteLen += snprintf(g_odd.note + g_odd.noteLen, sizeof(g_odd.note) - g_odd.noteLen, " [%s row %zu skew %.3f scale %.3g..%.3g t %.3g: %.4g %.4g %.4g %.4g / %.4g %.4g %.4g %.4g]", cur ? "cur" : "prev", i, g_lastSkew, g_lastSmin, g_lastSmax, g_lastT,
                                                g[0][0], g[0][1], g[0][2], g[0][3], g[3][0], g[3][1], g[3][2], g[3][3]); } }
            }
            float o0[4], o1[4];
            // A camera's world->screen-UV matrix (rows 0.5 (x + w), 0.5 (w - y), depth, w: in every per-view block,
            // also the blocks of other frames in the ring) passes the group test too, because the depth row says
            // almost nothing. Its eye transform is not the clip-space one: patched as a group it got the full
            // parallax shift where half belongs (and the wrong sign in y) -> everything the game looks up through
            // it in the right eye (temporal reprojection, screen-space passes) sat a few pixels off.
            // Recognised by: with the UV packing undone, the rows are a camera turned rigidly against ours.
            if (g_uvGroups && IsUvMatrix(cur ? b : bp, g[0], g[1], g[3])) {
                const float bx = 0.5f * x.Bx + 0.5f - 0.5f * x.Ax, by = 0.5f - 0.5f * x.Ay - 0.5f * x.By;
                for (int j = 0; j < 4; ++j) { o0[j] = x.Ax * g[0][j] + bx * g[3][j] + (j == 3 ? 0.5f * x.Cx : 0.0f); o1[j] = x.Ay * g[1][j] + by * g[3][j] - (j == 3 ? 0.5f * x.Cy : 0.0f); }
                memcpy(g[0], o0, 16); memcpy(g[1], o1, 16);
                for (int k = 0; k < 4; ++k) done[i + k] = 1;
                rows += 2; (s_groupsUv++, t_sig[3]++);
                i += 3; continue;
            }
            for (int j = 0; j < 4; ++j) { o0[j] = x.Ax * g[0][j] + x.Bx * g[3][j] + (j == 3 ? x.Cx : 0.0f); o1[j] = x.Ay * g[1][j] + x.By * g[3][j] + (j == 3 ? x.Cy : 0.0f); }
            memcpy(g[0], o0, 16); memcpy(g[1], o1, 16);
            for (int k = 0; k < 4; ++k) done[i + k] = 1;
            rows += 2; if (cur) (s_groups++, t_sig[1]++); else (s_groupsT++, t_sig[2]++);
            i += 3;
        }
    }
    // 2) Everything that carries the camera POSITION. The right eye is the left camera moved by D (world units): the
    //    camera position itself, camera->world matrices (rows = axes, 4th components = position) and view matrices
    //    (t = -R*pos). The deferred lighting rebuilds world positions with these: unpatched, every shadow in the
    //    right eye sat where the LEFT eye has it = no stereo depth, "attached to the headset" (headset tests 1-3).
    const float* D = g_patchD;
    if (g_patchPos && (D[0] != 0.0f || D[1] != 0.0f || D[2] != 0.0f) && fabsf(v.cam[0]) + fabsf(v.cam[1]) + fabsf(v.cam[2]) > 2.0f) {
        const float* cams[2] = { v.cam, g_prevCamOk ? g_prevCam : nullptr };
        auto unit = [](const float* q) { float l = q[0] * q[0] + q[1] * q[1] + q[2] * q[2]; return fabsf(l - 1.0f) < 2e-3f; };
        auto dot3 = [](const float* p, const float* q) { return p[0] * q[0] + p[1] * q[1] + p[2] * q[2]; };
        for (size_t i = 0; i < n; ++i) {
            if (done[i]) continue;
            float* a = f + i * 4;
            bool hit = false;
            for (int ci = 0; ci < 2 && !hit; ++ci) {
                const float* cam = cams[ci]; if (!cam) continue;
                float tol = 2e-3f + 2e-6f * (fabsf(cam[0]) + fabsf(cam[1]) + fabsf(cam[2]));
                if (i + 2 < n && !done[i + 1] && !done[i + 2]) {
                    float* b2 = a + 4; float* c2 = a + 8;
                    if (unit(a) && unit(b2) && unit(c2) && fabsf(dot3(a, b2)) < 2e-3f && fabsf(dot3(a, c2)) < 2e-3f && fabsf(dot3(b2, c2)) < 2e-3f) {
                        if (fabsf(a[3] - cam[0]) <= tol && fabsf(b2[3] - cam[1]) <= tol && fabsf(c2[3] - cam[2]) <= tol) {
                            a[3] += D[0]; b2[3] += D[1]; c2[3] += D[2];
                            done[i] = done[i + 1] = done[i + 2] = 1; (s_posInv++, t_sig[4]++); i += 2; hit = true; break;
                        }
                        float cp[3]; for (int j = 0; j < 3; ++j) cp[j] = -(a[j] * a[3] + b2[j] * b2[3] + c2[j] * c2[3]);
                        if (fabsf(cp[0] - cam[0]) <= 4 * tol && fabsf(cp[1] - cam[1]) <= 4 * tol && fabsf(cp[2] - cam[2]) <= 4 * tol) {
                            a[3] -= dot3(a, D); b2[3] -= dot3(b2, D); c2[3] -= dot3(c2, D);
                            done[i] = done[i + 1] = done[i + 2] = 1; (s_posView++, t_sig[5]++); i += 2; hit = true; break;
                        }
                    }
                }
                // The camera position inside a per-view block (c18; c20 two rows on is the size marker) belongs to a
                // draw that also gets the block's camera-relative rows. Objects come with positions the game has
                // already made relative to the LEFT camera: only shifted relative rows move them (house, people,
                // furniture had no parallax at all with "position moved, relative rows untouched"). With the
                // relative rows shifted, the block's camera position must stay, or terrain and grass move twice.
                if (g_blockRel && i + 2 < n) { const float* mk = f + (i + 2) * 4; if (mk[0] >= 64.0f && mk[1] >= 64.0f && fabsf(mk[2] * mk[0] - 1.0f) < 1e-3f && fabsf(mk[3] * mk[1] - 1.0f) < 1e-3f) { (s_posBlockKept++, t_sig[7]++); continue; } }
                if (fabsf(a[0] - cam[0]) <= tol && fabsf(a[1] - cam[1]) <= tol && fabsf(a[2] - cam[2]) <= tol && fabsf(cam[0]) + fabsf(cam[2]) > 1.0f) {
                    a[0] += D[0]; a[1] += D[1]; a[2] += D[2]; done[i] = 1; (s_posCam++, t_sig[6]++); hit = true;
                }
            }
        }
    }
    for (size_t i = 0; i < n; ++i) {
        if (done[i]) continue;
        float* r = f + i * 4;
        int fam = 0;   // 1 VP x, 2 VP y, 3 UV x, 4 UV y
        if (Match3(r, v.vp0)) fam = 1; else if (Match3(r, v.vp1)) fam = 2; else if (Match3(r, v.uv0)) fam = 3; else if (Match3(r, v.uv1)) fam = 4;
        if (!fam) continue;
        const float* key = fam == 1 ? v.vp0 : fam == 2 ? v.vp1 : fam == 3 ? v.uv0 : v.uv1;
        bool rel = fabsf(r[3]) < 1e-6f && fabsf(key[3]) > 1e-3f;
        if (!rel && !Close(r[3], key[3])) continue;
        float Ww = rel ? 0.0f : W[3];
        float A, B, C;
        switch (fam) {
        case 1: A = x.Ax; B = x.Bx; C = x.Cx; break;
        case 2: A = x.Ay; B = x.By; C = x.Cy; break;
        case 3: A = x.Ax; B = 0.5f * x.Bx + 0.5f - 0.5f * x.Ax; C = 0.5f * x.Cx; break;          // UV0 = 0.5 row0 + 0.5 W
        default: A = x.Ay; B = 0.5f - 0.5f * x.Ay - 0.5f * x.By; C = -0.5f * x.Cy; break;       // UV1 = -0.5 row1 + 0.5 W
        }
        // Camera-relative rows (w = 0) are the same for both eyes: the eye is in the camera POSITION, which the
        // position patch moves. Translating these rows as well moved everything drawn camera-relative twice
        // (grass / moss / ground cover floated above the terrain: headset test 6, dump01: -20 px against -7 px).
        if (rel && relPure) C = 0.0f;
        float o[4] = { A * r[0] + B * W[0], A * r[1] + B * W[1], A * r[2] + B * W[2], A * r[3] + B * Ww + C };
        memcpy(r, o, 16);
        rows++; (s_fam[fam - 1 + (rel ? 4 : 0)]++, t_sig[8 + fam - 1 + (rel ? 4 : 0)]++);
    }
}

bool SameSize(ID3D11Resource* a, ID3D11Texture2D* b) {
    D3D11_RESOURCE_DIMENSION dim; a->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    D3D11_TEXTURE2D_DESC x, y; static_cast<ID3D11Texture2D*>(a)->GetDesc(&x); b->GetDesc(&y);
    return x.Width == y.Width && x.Height == y.Height && x.Format == y.Format && x.SampleDesc.Count == 1 && x.MipLevels == y.MipLevels && x.ArraySize == y.ArraySize;
}
bool EnsureEyes(ID3D11Device* dev, ID3D11Texture2D* f) {
    D3D11_TEXTURE2D_DESC d; f->GetDesc(&d);
    if (g_eye[0] && d.Width == g_eyeW && d.Height == g_eyeH && d.Format == g_eyeFmt) return true;
    for (auto& e : g_eye) if (e) { e->Release(); e = nullptr; }
    D3D11_TEXTURE2D_DESC e = d;
    e.MipLevels = 1; e.ArraySize = 1; e.SampleDesc = {1, 0}; e.Usage = D3D11_USAGE_DEFAULT;
    e.BindFlags = D3D11_BIND_SHADER_RESOURCE; e.CPUAccessFlags = 0; e.MiscFlags = 0;
    for (auto& t : g_eye) if (FAILED(dev->CreateTexture2D(&e, nullptr, &t))) { LOGE("stereo: eye texture creation failed"); return false; }
    for (ID3D11Texture2D** t : { &g_eyeR2, &g_savePrev[0], &g_savePrev[1] }) { if (*t) { (*t)->Release(); *t = nullptr; } dev->CreateTexture2D(&e, nullptr, t); }
    g_eyeW = d.Width; g_eyeH = d.Height; g_eyeFmt = d.Format;
    LOGI("stereo: eye textures %ux%u format %d", d.Width, d.Height, d.Format);
    return true;
}

void DumpEyes(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    D3D11_TEXTURE2D_DESC d; g_eye[0]->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    std::vector<uint8_t> img[2];
    for (int e = 0; e < 2; ++e) {
        ID3D11Texture2D* st = nullptr;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return;
        ctx->CopyResource(st, g_eye[e]);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            img[e].resize(size_t(d.Width) * d.Height * 4);
            for (UINT y = 0; y < d.Height; ++y) memcpy(&img[e][size_t(y) * d.Width * 4], (uint8_t*)m.pData + size_t(y) * m.RowPitch, d.Width * 4);
            ctx->Unmap(st, 0);
        }
        st->Release();
        if (img[e].empty()) return;
        // BMP (bottom-up BGR); every g_dumpStep-th pixel (key dumps at 4K would be 25 MB per image)
        std::wstring path = DumpBase() + g_dumpTag + (e ? L"eye_right.bmp" : L"eye_left.bmp");
        FILE* f = _wfopen(path.c_str(), L"wb");
        if (!f) continue;
        UINT st2 = g_dumpStep < 1 ? 1 : UINT(g_dumpStep), ow = d.Width / st2, oh = d.Height / st2;
        uint32_t rowB = (ow * 3 + 3) & ~3u, size = 54 + rowB * oh;
        uint8_t h[54] = {'B', 'M'}; memcpy(h + 2, &size, 4); uint32_t off = 54, hs = 40; memcpy(h + 10, &off, 4); memcpy(h + 14, &hs, 4);
        int32_t w = ow, hh = oh; memcpy(h + 18, &w, 4); memcpy(h + 22, &hh, 4); uint16_t pl = 1, bpp = 24; memcpy(h + 26, &pl, 2); memcpy(h + 28, &bpp, 2);
        fwrite(h, 1, 54, f);
        std::vector<uint8_t> row(rowB, 0);
        bool bgr = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        for (int y = int(oh) - 1; y >= 0; --y) {
            const uint8_t* s = &img[e][size_t(y) * st2 * d.Width * 4];
            for (UINT x = 0; x < ow; ++x) { const uint8_t* q = s + size_t(x) * st2 * 4; row[x * 3 + 0] = q[bgr ? 0 : 2]; row[x * 3 + 1] = q[1]; row[x * 3 + 2] = q[bgr ? 2 : 0]; }
            fwrite(row.data(), 1, rowB, f);
        }
        fclose(f);
    }
    double diff = 0; uint64_t changed = 0;
    for (size_t i = 0; i < img[0].size(); i += 4) {
        int dd = abs(int(img[0][i]) - img[1][i]) + abs(int(img[0][i + 1]) - img[1][i + 1]) + abs(int(img[0][i + 2]) - img[1][i + 2]);
        diff += dd; if (dd > 24) changed++;
    }
    size_t px = img[0].size() / 4;
    LOGI("stereo: eye images written (eye_left.bmp / eye_right.bmp): mean |L-R| %.2f per pixel, %.1f%% of pixels differ clearly%s",
         diff / double(px), 100.0 * double(changed) / double(px), changed == 0 ? "  <-- IDENTICAL: stereo is not working" : "");
}
} // namespace

// Swapchain resize / recreation: let go of every game texture we reference.
void StereoReleaseRefs() {
    std::lock_guard<std::recursive_mutex> lk(g_immLock);
    if (g_final) { g_final->Release(); g_final = nullptr; }
    if (g_prevTex) { g_prevTex->Release(); g_prevTex = nullptr; }
    if (g_prevTexB) { g_prevTexB->Release(); g_prevTexB = nullptr; }
    for (auto& x : g_execs) { if (x.cl) x.cl->Release(); if (x.dsv) x.dsv->Release(); if (x.rtv) x.rtv->Release(); for (auto& r : x.rings) r.first->Release(); }
    g_execs.clear();   // lists and clear views may reference the swapchain's buffers
    g_backbuffer = nullptr; g_frameViewOk = false;
    WwmHudReleaseRefs();
    HistReleaseAll();
}
bool StereoInReplay() { return t_replay; }
ID3D11Resource* StereoFinalTarget() { return g_final; }
ID3D11Texture2D* StereoComposite() { return g_frameViewOk ? static_cast<ID3D11Texture2D*>(g_final) : nullptr; }
// ---- DX12 two-pass stereo: the same view search, eye transform and constant patch, on memory the DX12 side hands in.
static ViewRows s_d12v; static EyeXf s_d12xf; static ViewRows s_d12vPrev; static EyeXf s_d12xfPrev{}; static bool s_d12PrevOk = false, s_d12HaveCur = false; uint64_t s_d12Begin = 0, s_d12NoView = 0, s_d12Origin = 0, s_d12BadXf = 0;
// block = the frame's main per-view block (>= 96 rows), W x H = its size marker. False: no right eye for this frame.
bool StereoD12Begin(const uint8_t* block, size_t bytes, unsigned W, unsigned H, const HeadFrame& hf) {
    std::vector<uint8_t> d(block, block + bytes);
    ViewRows v;
    if (!FindView(d, W, H, v) || !v.ok) { s_d12NoView++; return false; }
    if (fabsf(v.cam[0]) + fabsf(v.cam[1]) + fabsf(v.cam[2]) < 2.0f) { s_d12Origin++; return false; }   // title / menus: see g_originMono
    { bool D12SceneOtherCamera(); if (D12SceneOtherCamera()) { s_d12Origin++; return false; } }   // a scene of another camera is shown flat: no right eye from a held head record either (0.10.21d did 3D bursts in the creator while its camera moved)
    float g[4], e[4];
    auto tans = [](const XrFovf& f, float* t) { t[0] = tanf(-f.angleLeft); t[1] = tanf(f.angleRight); t[2] = tanf(-f.angleDown); t[3] = tanf(f.angleUp); };
    tans(hf.eyeFov[0], g); tans(hf.eyeFov[1], e);
    const XrQuaternionf& q = hf.eyePose[0].orientation;
    float dd[3] = { hf.eyePose[1].position.x - hf.eyePose[0].position.x, hf.eyePose[1].position.y - hf.eyePose[0].position.y, hf.eyePose[1].position.z - hf.eyePose[0].position.z };
    float qx = -q.x, qy = -q.y, qz = -q.z, qw = q.w;
    float tx = 2 * (qy * dd[2] - qz * dd[1]), ty = 2 * (qz * dd[0] - qx * dd[2]), tz = 2 * (qx * dd[1] - qy * dd[0]);
    float lx = dd[0] + qw * tx + (qy * tz - qz * ty), ly = dd[1] + qw * ty + (qz * tx - qx * tz);
    float ox = lx * g_stereoUnits * g_config.worldScale, oy = ly * g_stereoUnits * g_config.worldScale;
    if (g_d12Test == 6) { ox *= 20.0f; oy *= 20.0f; }
    EyeXf xf = MakeXf(g, e, ox, oy);
    if (!Finite(xf)) { s_d12BadXf++; return false; }
    g_d12EyeOffX.store(ox, std::memory_order_relaxed); g_d12TanSum.store(fabsf(g[0]) + fabsf(g[1]), std::memory_order_relaxed);   // (world marks: dx12_bridge.cpp)
    { static DWORD said = 0; DWORD now = GetTickCount(); if (now - said >= 5000) { said = now; LOGI("d12 stereo: eye offset %.4f %.4f (units %.2f), left tans %.3f %.3f %.3f %.3f right %.3f %.3f %.3f %.3f | view row0 %.4f %.4f %.4f %.4f cam %.2f %.2f %.2f", ox, oy, g_stereoUnits, g[0], g[1], g[2], g[3], e[0], e[1], e[2], e[3], v.vp0[0], v.vp0[1], v.vp0[2], v.vp0[3], v.cam[0], v.cam[1], v.cam[2]); } }
    {   const float* fw = v.vp3; float rt[3], up[3];
        float kr = v.vp0[0] * fw[0] + v.vp0[1] * fw[1] + v.vp0[2] * fw[2], ku = v.vp1[0] * fw[0] + v.vp1[1] * fw[1] + v.vp1[2] * fw[2];
        for (int j = 0; j < 3; ++j) { rt[j] = v.vp0[j] - kr * fw[j]; up[j] = v.vp1[j] - ku * fw[j]; }
        float lr = sqrtf(rt[0] * rt[0] + rt[1] * rt[1] + rt[2] * rt[2]), lu = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        for (int j = 0; j < 3; ++j) g_patchD[j] = (lr > 1e-6f ? rt[j] / lr * ox : 0.0f) + (lu > 1e-6f ? up[j] / lu * oy : 0.0f);
    }
    s_d12vPrev = s_d12v; s_d12xfPrev = s_d12xf; s_d12PrevOk = s_d12HaveCur;   // the previous frame's set-up (right-eye motion vectors)
    g_frameView = v; g_frameViewOk = true; s_d12v = v; s_d12xf = xf; s_d12HaveCur = true;
    g_wFrame++; g_wNovel = 0; g_wNoteLen = 0; g_wNoted = 0; g_wNote[0] = 0; if (!g_wSeen.empty()) g_wSeen.clear();
    s_d12Begin++;
    return true;
}
void StereoD12EyeShift(float d[3]) { memcpy(d, g_patchD, 12); }
// Right-eye motion vectors (dx12_fovdlss.cpp): matrices between this frame's and the previous frame's clip spaces, in double
// (world positions are thousands of units). The left eye is the game's own view (s_d12v.vp); the right eye is it through
// this frame's eye transform (VP_R = X(xf) * VP). False = no previous set-up.
static void EyeVp(const ViewRows& v, const EyeXf& x, double o[16]) {
    for (int j = 0; j < 4; ++j) {
        o[0 + j] = double(x.Ax) * v.vp[0 + j] + double(x.Bx) * v.vp[12 + j] + (j == 3 ? double(x.Cx) : 0.0);
        o[4 + j] = double(x.Ay) * v.vp[4 + j] + double(x.By) * v.vp[12 + j] + (j == 3 ? double(x.Cy) : 0.0);
        o[8 + j] = v.vp[8 + j]; o[12 + j] = v.vp[12 + j];
    }
}
static bool Inv4(const double* m, double* inv) {
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (!(fabs(det) > 1e-30) || !std::isfinite(det)) return false;
    for (int i = 0; i < 16; ++i) inv[i] /= det;
    return true;
}
// M = right clip -> right previous clip (the right eye's own camera motion).
bool StereoD12RightReproj(double M[16]) {
    if (!s_d12PrevOk || !s_d12v.ok) return false;
    double a[16], b[16], inv[16];
    EyeVp(s_d12v, s_d12xf, a); EyeVp(s_d12vPrev, s_d12xfPrev, b);
    if (!Inv4(a, inv)) return false;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { double t = 0; for (int k = 0; k < 4; ++k) t += b[r * 4 + k] * inv[k * 4 + c]; M[r * 4 + c] = t; }
    return true;
}
// RL = right clip -> left clip (this frame), ML = left clip -> left previous clip (the left eye's camera motion).
bool StereoD12LeftMats(double RL[16], double ML[16]) {
    if (!s_d12PrevOk || !s_d12v.ok) return false;
    double R[16], L[16], Lp[16], iR[16], iL[16];
    EyeVp(s_d12v, s_d12xf, R);
    for (int i = 0; i < 16; ++i) { L[i] = s_d12v.vp[i]; Lp[i] = s_d12vPrev.vp[i]; }
    if (!Inv4(R, iR) || !Inv4(L, iL)) return false;
    for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
        double a = 0, b = 0;
        for (int k = 0; k < 4; ++k) { a += L[r * 4 + k] * iR[k * 4 + c]; b += Lp[r * 4 + k] * iL[k * 4 + c]; }
        RL[r * 4 + c] = a; ML[r * 4 + c] = b;
    }
    return true;
}
void StereoD12Describe(char* buf, size_t size) {
    snprintf(buf, size, "view cam %.3f %.3f %.3f | w row %.4f %.4f %.4f %.3f | eye shift %.4f %.4f %.4f | previous cam %s %.3f %.3f %.3f", s_d12v.cam[0], s_d12v.cam[1], s_d12v.cam[2], s_d12v.vp3[0], s_d12v.vp3[1], s_d12v.vp3[2], s_d12v.vp3[3], g_patchD[0], g_patchD[1], g_patchD[2], g_prevCamOk ? "ok" : "none", g_prevCam[0], g_prevCam[1], g_prevCam[2]);
}
// One region of constants: returns the right eye's version (same size) and adds the number of rows changed.
void StereoD12Patch(const uint8_t* data, size_t bytes, std::vector<uint8_t>& out, uint64_t& rows) {
    auto src = std::make_shared<std::vector<uint8_t>>(data, data + bytes);
    Snap pat = Patch(src, s_d12v, s_d12xf, rows);
    out.swap(*pat);
}
void StereoD12PatchInPlace(uint8_t* buf, size_t bytes, uint64_t& rows) { PatchRows(reinterpret_cast<float*>(buf), bytes / 16, s_d12v, s_d12xf, rows); }
void StereoD12TakeSig(uint32_t out[16]) { for (int i = 0; i < 16; ++i) { out[i] = t_sig[i]; t_sig[i] = 0; } }
bool StereoD12Parallel() { return !g_oddOn; }
void StereoD12End() { memcpy(g_prevVp, s_d12v.vp, 64); g_prevVpOk = true; memcpy(g_prevCam, s_d12v.cam, 12); g_prevCamOk = true; }
void StereoD12Report(char* buf, size_t size) {
    snprintf(buf, size, "d12 stereo: right-eye set-ups %llu (candidates rejected %llu, camera at origin %llu, bad transform %llu) | view search: marker ok %llu, rejects c19 %llu P %llu w3 %llu rel %llu uv %llu, frustum scale %llu (last p00 %.3f p11 %.3f, expected %.3f %.3f), accepted by head position %llu",
             (unsigned long long)s_d12Begin, (unsigned long long)s_d12NoView, (unsigned long long)s_d12Origin, (unsigned long long)s_d12BadXf,
             (unsigned long long)s_fvC20, (unsigned long long)s_fvC19, (unsigned long long)s_fvP, (unsigned long long)s_fvW3, (unsigned long long)s_fvRel, (unsigned long long)s_fvUv, (unsigned long long)s_fvHeadScale, s_fvLast[0], s_fvLast[1], s_fvLast[2], s_fvLast[3], (unsigned long long)s_fvHead);
    s_d12Begin = s_d12NoView = s_d12Origin = s_d12BadXf = 0;
}

bool D12Active(); bool D12FrameView(float cam[3], float vp[16]);
bool StereoFrameView(float camPos[3], float vp[16]) {
    if (D12Active()) return D12FrameView(camPos, vp);   // DX12: from the bound constant blocks (dx12_view.cpp)
    if (!g_frameViewOk) return false;
    memcpy(camPos, g_frameView.cam, 12); memcpy(vp, g_frameView.vp, 64);
    return true;
}

void StereoOnMap(ID3D11Resource* r, int type, void* ptr) {
    if (t_replay || type != D3D11_MAP_WRITE_DISCARD || !ptr || !IsRing(r)) return;
    Ring& g = g_rings[r]; g.ptr = ptr; g.open = true;
}

void StereoOnUnmap(ID3D11Resource* r) {
    if (t_replay) return;
    auto it = g_rings.find(r);
    if (it == g_rings.end() || !it->second.open) return;
    Ring& g = it->second;
    // The mapping can be shorter than the buffer says (crash in the game's settings menu, headset test 5:
    // read past the end at a page boundary): never copy what the OS does not confirm.
    if (!Writable(g.ptr, 65536)) { g.snap.reset(); g.open = false; g.ptr = nullptr; s_badMap++; return; }
    g.snap = std::make_shared<std::vector<uint8_t>>((uint8_t*)g.ptr, (uint8_t*)g.ptr + 65536);
    g.open = false; g.ptr = nullptr; g.gen = g_gen;
}

// The game's "camera position" constant does NOT follow the view matrix the mod sets: it stays at the game's own
// camera (test 080: equal to the un-tracked position in every frame while the view swayed 0.4 m). Lighting rebuilds
// world positions as camera position + view ray * depth, so every shadow was looked up from the wrong place and
// moved with the headset. Fix (config FixCameraPosition): before the game's lists execute, replace that position
// (current and last frame's) in all of this frame's constants by the real one, solved from the view-projection.
uint64_t g_fixGen = 0; bool g_fixOk = false; float g_fixStale[2][3] = {}, g_fixTrue[2][3] = {}; bool g_fixPrevOk = false;
bool g_fixDone = false; uint64_t s_fixSkipped = 0;
uint64_t s_fixRings = 0, s_fixTriples = 0, s_fixNoView = 0, s_fixFrames = 0; float s_fixLastDelta = 0;
bool SolveCamPos(const ViewRows& v, float out[3]) {
    const float* r0 = v.vp0; const float* r1 = v.vp1; const float* r2 = v.vp3;
    double a[3][4] = { { r0[0], r0[1], r0[2], -r0[3] }, { r1[0], r1[1], r1[2], -r1[3] }, { r2[0], r2[1], r2[2], -r2[3] } };
    for (int c = 0; c < 3; ++c) {
        int p = c; for (int r = c + 1; r < 3; ++r) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-9) return false;
        if (p != c) for (int k = 0; k < 4; ++k) std::swap(a[p][k], a[c][k]);
        for (int r = 0; r < 3; ++r) if (r != c) { double f = a[r][c] / a[c][c]; for (int k = c; k < 4; ++k) a[r][k] -= f * a[c][k]; }
    }
    for (int c = 0; c < 3; ++c) out[c] = float(a[c][3] / a[c][c]);
    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}
void FixCamPosOwnPass(ID3D11DeviceContext* ctx) {
    if (!g_fixCamPos || !g_final) return;
    if (g_fixGen != g_gen) {
        g_fixGen = g_gen;
        g_fixPrevOk = g_fixOk; memcpy(g_fixStale[1], g_fixStale[0], 12); memcpy(g_fixTrue[1], g_fixTrue[0], 12);
        g_fixOk = false; g_fixDone = false;
    }
    if (g_fixDone) return;
    if (!g_fixOk) {
        D3D11_TEXTURE2D_DESC fd; static_cast<ID3D11Texture2D*>(g_final)->GetDesc(&fd);
        ViewRows tv;
        for (auto& kv : g_rings) if (!kv.second.open && kv.second.snap && kv.second.gen == g_gen && kv.second.fixedSnap != kv.second.snap.get() && FindView(*kv.second.snap, fd.Width, fd.Height, tv)) break;
        float tp[3];
        if (!tv.ok || !SolveCamPos(tv, tp)) { s_fixNoView++; return; }
        float dx = tp[0] - tv.cam[0], dy = tp[1] - tv.cam[1], dz = tp[2] - tv.cam[2], dl = sqrtf(dx * dx + dy * dy + dz * dz);
        if (dl > 20.0f) { s_fixNoView++; return; }   // not a sane head offset: leave the frame alone
        // A camera at/near the origin (title and login screens): its "position" is a triple of zeros, which is
        // everywhere in the constants - replacing those hung the GPU at the title screen (test 084). Also nothing
        // to do when the two agree.
        if (fabsf(tv.cam[0]) + fabsf(tv.cam[1]) + fabsf(tv.cam[2]) < 2.0f || dl < 2e-3f) { g_fixOk = false; s_fixSkipped++; g_fixGen = g_gen; g_fixDone = true; return; }
        memcpy(g_fixStale[0], tv.cam, 12); memcpy(g_fixTrue[0], tp, 12); g_fixOk = true; s_fixFrames++; s_fixLastDelta = dl;
        static int logs = 0; if (logs++ < 6) LOGI("camera position fix: game constant (%.4f %.4f %.4f), view-projection says (%.4f %.4f %.4f), %.4f apart", tv.cam[0], tv.cam[1], tv.cam[2], tp[0], tp[1], tp[2], dl);
    }
    t_replay = true;
    for (auto& kv : g_rings) {
        Ring& g = kv.second;
        if (g.open || !g.snap || g.gen != g_gen || g.fixedSnap == g.snap.get()) continue;
        g.fixedSnap = g.snap.get();
        const float* f = reinterpret_cast<const float*>(g.snap->data()); size_t nf = g.snap->size() / 4;
        Snap out; float* o = nullptr; uint64_t hits = 0;
        for (size_t j = 0; j + 3 <= nf; ++j) {
            for (int k = 0; k < (g_fixPrevOk ? 2 : 1); ++k) {
                const float* st = g_fixStale[k];
                if (fabsf(f[j] - st[0]) > 1e-3f || fabsf(f[j + 1] - st[1]) > 1e-3f || fabsf(f[j + 2] - st[2]) > 1e-3f) continue;
                if (!out) { out = std::make_shared<std::vector<uint8_t>>(*g.snap); o = reinterpret_cast<float*>(out->data()); }
                o[j] = g_fixTrue[k][0]; o[j + 1] = g_fixTrue[k][1]; o[j + 2] = g_fixTrue[k][2]; hits++; j += 2; break;
            }
        }
        if (!out) continue;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(kv.first, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) continue;
        if (m.pData && Writable(m.pData, 65536)) { memcpy(m.pData, out->data(), 65536); g.snap = out; g.fixedSnap = out.get(); s_fixRings++; s_fixTriples += hits; }
        ctx->Unmap(kv.first, 0);
    }
    t_replay = false;
}

uint64_t g_testGen = 0;
// Diagnostic (StereoTestShift): patch the GAME'S OWN pass (rows + World*ViewProj matrices, every ring) just before
// its first list executes, in alternating 10 s periods. Ground truth for "is the patch complete".
void TestShiftOwnPass(ID3D11DeviceContext* ctx) {
    if (g_testGen == g_gen) return;
    g_testGen = g_gen;
    if (!((GetTickCount64() / 10000) & 1) || !g_final) return;
    D3D11_TEXTURE2D_DESC fd; static_cast<ID3D11Texture2D*>(g_final)->GetDesc(&fd);
    ViewRows tv;
    for (auto& kv : g_rings) if (!kv.second.open && kv.second.snap && kv.second.gen == g_gen && FindView(*kv.second.snap, fd.Width, fd.Height, tv)) break;
    if (!tv.ok) return;
    EyeXf x{1.0f, 0.0f, -g_testShift, 1.0f, 0.0f, 0.0f};
    g_patchD[0] = g_patchD[1] = g_patchD[2] = 0.0f;
    t_replay = true;
    for (auto& kv : g_rings) {
        if (kv.second.open || !kv.second.snap || kv.second.gen != g_gen) continue;
        uint64_t rows = 0;
        Snap pt = Patch(kv.second.snap, tv, x, rows);
        if (!rows) continue;
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(kv.first, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) continue;
        memcpy(m.pData, pt->data(), 65536);
        ctx->Unmap(kv.first, 0);
        s_testRows += rows; s_testRings++;
    }
    t_replay = false;
}

void StereoOnExecute(ID3D11DeviceContext* ctx, ID3D11CommandList* cl) {
    if (t_replay || !cl) return;
    std::lock_guard<std::recursive_mutex> lk(g_immLock);
    FixCamPosOwnPass(ctx);
    if (g_testShift != 0.0f) TestShiftOwnPass(ctx);
    Exec e; e.cl = cl; cl->AddRef();
    { std::lock_guard<std::mutex> tl(g_tagM); auto it = g_tags.find(cl); if (it != g_tags.end()) { e.tag = it->second; g_tags.erase(it); } }
    if (g_config.foveation || g_vrsImmUsed) { g_vrsImmUsed = true; VrsImmList(ctx, g_config.foveation && e.tag.colorBinds > 0 && e.tag.sceneBinds == e.tag.colorBinds); }
    // only rings written this or the previous frame (older ones may have been released by the game); referenced until Present
    for (auto& kv : g_rings) if (!kv.second.open && kv.second.snap && kv.second.gen + 1 >= g_gen) { kv.first->AddRef(); e.rings.push_back({ kv.first, kv.second.snap }); }
    g_execs.push_back(std::move(e));
}

// config StereoPatchEarly: compute the right eye's constants WHILE the GPU still draws the left eye (the wait
// then only covers what is left), instead of after it. Same data, same order of GPU commands.
int g_patchEarly = 1;
int g_skipShadow = 0;           // config StereoSkipShadowLists: lists that only fill shadow maps are not run again for the right eye
uint64_t s_shadowSkipped = 0;
// Shadow maps / atlases are square or power-of-two sized; the picture's own depth buffer has the frustum's shape.
bool IsShadowList(const ListTag& t) {
    if (t.colorBinds != 0 || t.depthOnlyBinds == 0 || t.mixedDepth || t.dw < 512 || t.dh < 512) return false;
    auto pot = [](unsigned v) { return (v & (v - 1)) == 0; };
    return t.dw == t.dh || (pot(t.dw) && pot(t.dh));
}
void StereoOnDefSetRT(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d) {
    bool color = false; if (r) for (UINT i = 0; i < n && i < 8; ++i) if (r[i]) { color = true; break; }
    if (!color && !d) return;
    ListTag& t = t_tags[c];
    if (color) { if (t.colorBinds < 65535) t.colorBinds++;
        unsigned sw = 0, sh = 0;
        if (d && r[0] && VrsSceneSize(sw, sh)) {   // scene pass = first colour target of the scene size, with a depth buffer
            ID3D11Resource* res = nullptr; r[0]->GetResource(&res);
            if (res) { D3D11_RESOURCE_DIMENSION dim; res->GetType(&dim);
                if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC td; static_cast<ID3D11Texture2D*>(res)->GetDesc(&td); if (td.Width == sw && td.Height == sh && td.SampleDesc.Count == 1 && t.sceneBinds < 65535) t.sceneBinds++; }
                res->Release(); }
        }
        return; }
    if (t.depthOnlyBinds < 65535) t.depthOnlyBinds++;
    ID3D11Resource* res = nullptr; d->GetResource(&res);
    if (res) {
        D3D11_RESOURCE_DIMENSION dim; res->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC td; static_cast<ID3D11Texture2D*>(res)->GetDesc(&td);
            uint16_t w = uint16_t(td.Width > 65535 ? 65535 : td.Width), h = uint16_t(td.Height > 65535 ? 65535 : td.Height);
            if (t.dw && (t.dw != w || t.dh != h)) t.mixedDepth = true;
            t.dw = w; t.dh = h;
        }
        res->Release();
    }
}
void StereoOnDefFinish(ID3D11DeviceContext* c, ID3D11CommandList* cl) {
    auto it = t_tags.find(c);
    ListTag t; if (it != t_tags.end()) { t = it->second; t_tags.erase(it); }
    if (!cl) return;
    std::lock_guard<std::mutex> lk(g_tagM);
    if (g_tags.size() > 4096) g_tags.clear();
    g_tags[cl] = t;
}
void StereoOnDefClearDSV() { s_defDsClears++; }
void StereoOnImmClearDSV(ID3D11DepthStencilView* d, UINT flags, float z, UINT8 st) {
    if (t_replay || !d || HistIsInternal()) return;
    s_immDsClears++;
    std::lock_guard<std::recursive_mutex> lk(g_immLock);
    if (g_execs.size() > 512) return;
    Exec e; e.dsv = d; d->AddRef(); e.dsFlags = flags; e.z = z; e.st = st;
    g_execs.push_back(std::move(e));
}
void StereoOnImmClearRTV(ID3D11RenderTargetView* r, const float col[4]) {
    if (t_replay || !r || HistIsInternal()) return;
    s_immRtClears++;
    std::lock_guard<std::recursive_mutex> lk(g_immLock);
    if (g_execs.size() > 512) return;
    Exec e; e.rtv = r; r->AddRef(); memcpy(e.col, col, 16);
    g_execs.push_back(std::move(e));
}

void StereoOnCopy(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
    if (t_replay || !dst || !src || !g_scW) return;
    if (src == g_final) {   // the game's frame-start copy of the previous frame
        if (g_cleanLeftValid && g_eye[0] && ctx) {   // remove the UI the desktop composite drew over F
            g_cleanLeftValid = false;
            bool was = t_replay; t_replay = true; HistSetInternal(true);
            ctx->CopyResource(g_final, g_eye[g_cleanEye]);
            HistSetInternal(false); t_replay = was;
        }
        if (dst != g_backbuffer && dst != g_prevTex) {   // (the game alternates between two textures)
            dst->AddRef(); if (g_prevTexB) g_prevTexB->Release(); g_prevTexB = g_prevTex; g_prevTex = dst;
            HistExclude(dst);   // handled explicitly (written outside the lists)
            static int logs = 0; if (logs++ < 4) LOGI("stereo: previous-frame texture %p", dst);
        }
        return;
    }
    // The game composites into its own swapchain-sized target and copies it to the back buffer at the start of
    // the next frame: a full-size copy from a render target is that composite.
    D3D11_RESOURCE_DIMENSION d1, d2; src->GetType(&d1); dst->GetType(&d2);
    if (d1 != D3D11_RESOURCE_DIMENSION_TEXTURE2D || d2 != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return;
    D3D11_TEXTURE2D_DESC s, d; static_cast<ID3D11Texture2D*>(src)->GetDesc(&s); static_cast<ID3D11Texture2D*>(dst)->GetDesc(&d);
    if (s.Width != g_scW || s.Height != g_scH || d.Width != s.Width || d.Height != s.Height || !(s.BindFlags & D3D11_BIND_RENDER_TARGET)) return;
    // F is the swapchain's back buffer in this game (scene + UI are drawn into it; the copy at frame start saves
    // the previous frame). Our reference keeps the swapchain alive: StereoReleaseRefs drops it before every
    // ResizeBuffers / CreateSwapChain, otherwise the game's new flip swapchain fails (E_ACCESSDENIED, black window).
    if (g_final && dst != g_backbuffer) {   // keep a known target unless it no longer matches the swapchain size
        D3D11_TEXTURE2D_DESC fd; static_cast<ID3D11Texture2D*>(g_final)->GetDesc(&fd);
        if (fd.Width == g_scW && fd.Height == g_scH) return;
    }
    src->AddRef();
    if (g_final) g_final->Release();
    g_final = src;
    HistExclude(src);
    LOGI("stereo: composite target %p %ux%u format %d (copied to %s)", src, s.Width, s.Height, s.Format, dst == g_backbuffer ? "the back buffer" : "a same-size texture");
}

// Diagnostic: checksum of a 64x64 block in the middle of a texture (read back; slow - only on request).
bool g_probeNext = false; int g_prevSwapOn = 1;   // config StereoPrevSwap (test): 0 = the game's previous-frame textures are not exchanged per eye
static uint32_t Probe(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Resource* r) {
    if (!r) return 0;
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim); if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return 0;
    D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d; sd.Width = 64; sd.Height = 64; sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr; if (FAILED(dev->CreateTexture2D(&sd, nullptr, &st))) return 0;
    D3D11_BOX b{ d.Width / 2 - 32, d.Height / 2 - 32, 0, d.Width / 2 + 32, d.Height / 2 + 32, 1 };
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, r, 0, &b);
    uint32_t h = 2166136261u; D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { for (int y = 0; y < 64; ++y) { const uint8_t* q = (const uint8_t*)m.pData + size_t(y) * m.RowPitch; for (int x = 0; x < 256; ++x) h = (h ^ q[x]) * 16777619u; } ctx->Unmap(st, 0); }
    st->Release(); return h;
}
bool g_presentStereo = false;   // this Present went out as a stereo pair (the UI snapshot was taken)
void StereoPresentInner(IDXGISwapChain* sc);
void StereoOnPresent(IDXGISwapChain* sc) {
    static bool hudCfg = false; if (!hudCfg) { hudCfg = true; WwmHudConfigure(); }
    g_presentStereo = false;
    g_cleanLeftValid = false;
    HistOnPresent();
    HistSetInternal(true);
    bool ui = WwmHudBeginPresent();
    StereoPresentInner(sc);
    if (g_frameViewOk) { memcpy(g_prevVp, g_frameView.vp, 64); g_prevVpOk = true; } else g_prevVpOk = false;
    if (g_frameViewOk) { memcpy(g_prevCam, g_frameView.cam, 12); g_prevCamOk = true; } else g_prevCamOk = false;
    if (ui) {   // the UI no longer lands in F: put it back for the monitor (and flat frames)
        ID3D11Device* dev = nullptr; sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev);
        if (dev) {
            ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
            if (ctx) { std::lock_guard<std::recursive_mutex> lk(g_immLock); WwmHudComposite(ctx, g_presentStereo); ctx->Release(); }
            dev->Release();
        }
    }
    HistSetInternal(false);
}
void StereoPresentInner(IDXGISwapChain* sc) {
    std::vector<Exec> execs;
    {
        std::lock_guard<std::recursive_mutex> lk(g_immLock);
        execs.swap(g_execs);
        g_gen++;
    }
    struct Rel { std::vector<Exec>& e; ~Rel() { for (auto& x : e) { if (x.cl) x.cl->Release(); if (x.dsv) x.dsv->Release(); if (x.rtv) x.rtv->Release(); for (auto& r : x.rings) r.first->Release(); } } } rel{execs};
    // back buffer identity for the next frame's copy (the swapchain flips at Present: GetBuffer(0) after it)
    s_frames++;
    g_frameViewOk = false;
    if (!g_stereoOn || execs.empty() || !g_final) return;

    ID3D11Device* dev = nullptr; sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev);
    if (!dev) return;
    ID3D11DeviceContext* ctx = nullptr; dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC fd; static_cast<ID3D11Texture2D*>(g_final)->GetDesc(&fd);
    if (g_vrsImmUsed) VrsImmList(ctx, false);   // nothing of the mod's own drawing may run foveated

    LARGE_INTEGER t0, t1, qf; QueryPerformanceCounter(&t0); QueryPerformanceFrequency(&qf);
    std::lock_guard<std::recursive_mutex> lk(g_immLock);
    // this frame's camera rows
    ViewRows v;
    bool extraCam = false;
    { size_t nr = 0; for (auto& ex : execs) nr += ex.rings.size(); if (!nr) s_noRingFrames++; }
    {   // each ring snapshot once (the same snapshot is seen by many lists)
        std::unordered_set<const std::vector<uint8_t>*> seen;
        // Head-tracked: first look in ALL rings for the camera at the position the head tracking set. A frame's
        // rings also hold other cameras (one at the origin among them); taking the first block that looks like
        // a camera picked such a one a few times a minute -> the right eye was built from the wrong camera for
        // one frame = the "flash" in the right eye only (tests 152-157).
        if (HeadTrackedMode())
            for (auto it = execs.rbegin(); it != execs.rend() && !v.ok; ++it)
                for (auto& rs : it->rings) { if (!seen.insert(rs.second.get()).second) continue; if (FindView(*rs.second, fd.Width, fd.Height, v, true)) break; }
        // Frames in which the old search (first camera-like block) would have found a camera at the origin: the
        // game renders something extra in them (a few times a minute). Replayed, exactly these frames give the
        // right eye one frame of brighter haze (157: shown without replay = no flash; 159: replayed with the
        // right camera = flash still there). Until that extra pass is understood the frame is not shown at all:
        // the headset keeps the previous pair for one frame, reprojected (same as the "ring open" skip).
        if (v.ok && g_extraSkip && fabsf(v.cam[0]) + fabsf(v.cam[1]) + fabsf(v.cam[2]) >= 2.0f) {
            ViewRows v2; std::unordered_set<const std::vector<uint8_t>*> seen2;
            for (auto it = execs.rbegin(); it != execs.rend() && !v2.ok; ++it)
                for (auto& rs : it->rings) { if (!seen2.insert(rs.second.get()).second) continue; if (FindView(*rs.second, fd.Width, fd.Height, v2)) break; }
            extraCam = v2.ok && fabsf(v2.cam[0]) + fabsf(v2.cam[1]) + fabsf(v2.cam[2]) < 2.0f;
        }
        if (!v.ok) { if (HeadTrackedMode()) s_viewFallback++; seen.clear(); v = ViewRows{};
            for (auto it = execs.rbegin(); it != execs.rend() && !v.ok; ++it)
                for (auto& rs : it->rings) { if (!seen.insert(rs.second.get()).second) continue; if (FindView(*rs.second, fd.Width, fd.Height, v)) break; } }
    }
    if (!v.ok) { s_noView++; ctx->Release(); dev->Release(); return; }
    g_frameView = v; g_frameViewOk = true;
    { int aw, ah, gw = 0, gh = 0; RenderResLimited(aw, ah, gw, gh); VrsFrame(ctx, gw > 0 ? uint32_t(gw) : fd.Width, gh > 0 ? uint32_t(gh) : fd.Height, v.p00, v.p11); }
    if (extraCam) { s_extraSkip++; if (g_captureLog.load()) LOGI("replay: frame not shown (extra origin camera in this frame)"); ctx->Release(); dev->Release(); return; }
    if (!g_stereoReplay) { ctx->Release(); dev->Release(); return; }
    if (!EnsureEyes(dev, static_cast<ID3D11Texture2D*>(g_final))) { ctx->Release(); dev->Release(); return; }

    // Frusta: head-tracked native stereo = the game rendered the left eye (head_tracking: left eye pose + FOV); the
    // right eye comes from this frame's head record. Otherwise (flat test) both eyes use the game's own frustum and
    // the right eye is shifted by StereoIpd.
    HeadFrame hf{}; bool tracked = HeadTrackedMode() && HeadTrackTakeFrame(nullptr, hf);
    float g[4], e[4]; float ox, oy;
    if (tracked) {
        auto tans = [](const XrFovf& f, float* t) { t[0] = tanf(-f.angleLeft); t[1] = tanf(f.angleRight); t[2] = tanf(-f.angleDown); t[3] = tanf(f.angleUp); };
        tans(hf.eyeFov[0], g); tans(hf.eyeFov[1], e);
        // right eye position in the left eye's view space (XR: x right, y up, -z forward)
        const XrQuaternionf& q = hf.eyePose[0].orientation;
        float d[3] = { hf.eyePose[1].position.x - hf.eyePose[0].position.x, hf.eyePose[1].position.y - hf.eyePose[0].position.y, hf.eyePose[1].position.z - hf.eyePose[0].position.z };
        // rotate d by the inverse of q
        float qx = -q.x, qy = -q.y, qz = -q.z, qw = q.w;
        float tx = 2 * (qy * d[2] - qz * d[1]), ty = 2 * (qz * d[0] - qx * d[2]), tz = 2 * (qx * d[1] - qy * d[0]);
        float lx = d[0] + qw * tx + (qy * tz - qz * ty), ly = d[1] + qw * ty + (qz * tx - qx * tz);
        ox = lx * g_stereoUnits * g_config.worldScale; oy = ly * g_stereoUnits * g_config.worldScale;
    } else {
        g[0] = g[1] = 1.0f / v.p00; g[2] = g[3] = 1.0f / v.p11;
        memcpy(e, g, sizeof(e));
        ox = g_stereoIpd * g_stereoUnits * g_config.worldScale; oy = 0;
    }
    const bool capLogEarly = g_captureLog.load();
    EyeXf xf = MakeXf(g, e, ox, oy);
    if (!Finite(xf)) { s_badXf++; ctx->Release(); dev->Release(); return; }
    { static uint64_t n = 0; g_diagSeqNow++; g_diagFrame = ((g_posDiag && (++n % 90 == 60)) || g_ringsReq.load() == 1) && HeadGamePosition(v.cam, g_diagG);
      if (g_diagFrame && g_diagLogs < 40) LOGI("posdiag: frame camera (%.4f %.4f %.4f), game position (%.4f %.4f %.4f)", v.cam[0], v.cam[1], v.cam[2], g_diagG[0], g_diagG[1], g_diagG[2]); }
    {   // world-space eye offset: camera right / up from the VP rows (forward = w row), times the offset
        const float* fw = v.vp3; float rt[3], up[3];
        float kr = v.vp0[0] * fw[0] + v.vp0[1] * fw[1] + v.vp0[2] * fw[2], ku = v.vp1[0] * fw[0] + v.vp1[1] * fw[1] + v.vp1[2] * fw[2];
        for (int j = 0; j < 3; ++j) { rt[j] = v.vp0[j] - kr * fw[j]; up[j] = v.vp1[j] - ku * fw[j]; }
        float lr = sqrtf(rt[0] * rt[0] + rt[1] * rt[1] + rt[2] * rt[2]), lu = sqrtf(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        for (int j = 0; j < 3; ++j) g_patchD[j] = (lr > 1e-6f ? rt[j] / lr * ox : 0.0f) + (lu > 1e-6f ? up[j] / lu * oy : 0.0f);
    }
    // Camera at / near the origin = title, login and some full-screen menu scenes. Nothing there has a usable
    // position to give the right eye, and replaying those frames (240 fps, ~1000 falsely matched rows per frame)
    // ended in a GPU hang (DXGI_ERROR_DEVICE_HUNG, test 156 after 37 s on the title screen; the user's crash when
    // going to the main menu has the same signature). Show the game's own picture to both eyes instead.
    if (g_originMono && fabsf(v.cam[0]) + fabsf(v.cam[1]) + fabsf(v.cam[2]) < 2.0f) {
        ctx->CopyResource(g_eye[0], g_final);
        ID3D11Texture2D* hud0 = WwmHudTakeFrame(ctx);
        g_presentStereo = hud0 != nullptr;
        ctx->CopyResource(g_eye[1], g_final);
        g_cleanLeftValid = true; g_cleanEye = 0;
        s_originFrames++;
        if (capLogEarly) LOGI("replay: none (camera at the origin: both eyes get the game's picture)");
        if (g_dumpKey.exchange(false)) { g_dumpTag = L"dump_origin_"; g_dumpStep = 2; DumpEyes(dev, ctx); WwmHudDump(dev, ctx); g_dumpTag.clear(); g_dumpStep = 1; }
        if (tracked && g_config.activeMode == Config::Native) XrPublishStereo(g_eye[0], g_eye[1], hf, hud0);
        ctx->Release(); dev->Release(); return;
    }
    auto testHooks = [&] {
    {   // test hook: "live.txt" in the mod folder = config keys applied now
        static uint64_t nlive = 0;
        if (++nlive % 30 == 15) { std::wstring p = ModDir() + L"\\live.txt"; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { if (LoadConfigPath(p, false)) LOGI("live.txt applied"); DeleteFileW(p.c_str()); } }
    }
    {   // test hook: an empty file "dump.now" in the mod folder asks for one dump of both eyes + the UI image
        static uint64_t nchk = 0;
        if (++nchk % 30 == 0) { std::wstring p = ModDir() + L"\\dump.now"; if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { DeleteFileW(p.c_str()); g_probeNext = true; DumpEyes(dev, ctx); WwmHudDump(dev, ctx); LOGI("stereo: dump.now -> eye and UI images written"); } }
    }
    };
    // Alternate-eye rendering: this game frame IS one eye (wwm_head.cpp gave the camera that eye's pose). No second
    // pass: the picture goes to that eye's texture, the other eye keeps its last picture and is submitted with the
    // pose it was rendered with (the headset runtime reprojects each eye from its own pose).
    if (tracked && hf.afrEye1) {
        const int E = hf.afrEye1 - 1;
        static HeadFrame lastEye[2]; static bool have[2] = { false, false }; static uint64_t lastTick = 0;
        const uint64_t nowTick = GetTickCount64();
        if (!g_afrWas || nowTick - lastTick > 500) { have[0] = have[1] = false; LOGI("stereo: alternate-eye rendering (AFR) active, %ux%u per eye (last AFR frame %llu ms ago)", fd.Width, fd.Height, (unsigned long long)(nowTick - lastTick)); }
        g_afrWas = true; g_cleanEye = E;
        lastTick = nowTick;
        // t_replay: these copies are the mod's own. Without it the copy hook (StereoOnCopy) takes every copy out of F
        // for the game's "previous frame" copy and registers the eye textures as previous-frame textures; the
        // two-pass mode then restored the right eye from its own saved copy every frame = a frozen right eye after
        // leaving AFR (tests 186-189).
        t_replay = true;
        ctx->CopyResource(g_eye[E], g_final); lastEye[E] = hf; have[E] = true;
        if (!have[1 - E]) { ctx->CopyResource(g_eye[1 - E], g_final); lastEye[1 - E] = hf; lastEye[1 - E].eyePose[1 - E] = hf.eyePose[E]; lastEye[1 - E].eyeFov[1 - E] = hf.eyeFov[E]; have[1 - E] = true; }
        t_replay = false;
        HeadFrame pub = hf; pub.eyePose[1 - E] = lastEye[1 - E].eyePose[1 - E]; pub.eyeFov[1 - E] = lastEye[1 - E].eyeFov[1 - E];
        ID3D11Texture2D* hudA = WwmHudTakeFrame(ctx);
        g_presentStereo = hudA != nullptr; g_cleanLeftValid = true; s_afr[E]++;
        if (capLogEarly) LOGI("afr: eye %d, cam (%.3f %.3f %.3f)", E, v.cam[0], v.cam[1], v.cam[2]);
        if (g_dumpKey.exchange(false)) {
            static int nDumpA = 0; wchar_t tag[32]; swprintf(tag, 32, L"dump_afr%02d_", ++nDumpA);
            D3D11_TEXTURE2D_DESC ed; g_eye[0]->GetDesc(&ed);
            g_dumpTag = tag; g_dumpStep = ed.Width > 2400 ? 3 : (ed.Width > 1400 ? 2 : 1);
            DumpEyes(dev, ctx); WwmHudDump(dev, ctx); g_dumpTag.clear(); g_dumpStep = 1;
            LOGI("F11: dump written (dump_afr%02d_*.bmp in the mod folder)", nDumpA);
        }
        testHooks();
        if (g_config.activeMode == Config::Native) XrPublishStereo(g_eye[0], g_eye[1], pub, hudA);
        ctx->Release(); dev->Release(); return;
    }
    if (g_afrWas) {   // back from alternate-eye rendering: the right eye's temporal state is old - start as on the first replay
        g_afrWas = false; g_stereoFrames = 0; HistDropRight();
        LOGI("stereo: back to two passes per frame (right-eye history restarted)");
    }
    g_cleanEye = 0;
    // a ring the game is filling right now (next frame) must not be used by executed lists: skip this replay
    for (auto& ex : execs) for (auto& rs : ex.rings) { auto it = g_rings.find(rs.first); if (it != g_rings.end() && it->second.open) { s_skipOpen++; if (g_captureLog.load()) LOGI("replay: SKIPPED (a ring is open: the game is already filling the next frame)"); ctx->Release(); dev->Release(); return; } }
    // Mode 1 (default): the driver resolves a dynamic ring to its memory version when the list is RECORDED, so
    // the replay must find the patched data in that same version: Map(WRITE_NO_OVERWRITE) after the GPU has
    // finished the left eye. Only possible when every ring still holds this frame's version (one per ring).
    std::unordered_map<ID3D11Resource*, std::vector<uint8_t>*> frameRing;
    if (g_stereoUpload == 1) {
        for (auto& ex : execs) for (auto& rs : ex.rings) {
            auto ins = frameRing.emplace(rs.first, rs.second.get());
            auto it = g_rings.find(rs.first);
            bool stale = (!ins.second && ins.first->second != rs.second.get()) || it == g_rings.end() || it->second.snap.get() != rs.second.get();
            if (stale) { s_skipStale++; if (g_captureLog.load()) LOGI("replay: SKIPPED (a ring was refilled within the frame or since)"); ctx->Release(); dev->Release(); return; }
        }
    }
    ctx->CopyResource(g_eye[0], g_final);                     // left eye = the game's own pass
    ID3D11Texture2D* hud = WwmHudTakeFrame(ctx);
    g_presentStereo = hud != nullptr;
    const bool patchEarly = g_patchEarly != 0;
    LARGE_INTEGER waitT0{}; bool waitPending = false;
    auto pollWait = [&] {
        if (!waitPending) return; waitPending = false;
        LARGE_INTEGER w1; BOOL done = FALSE;
        while (ctx->GetData(g_evt, &done, sizeof(done), 0) != S_OK || !done) {
            QueryPerformanceCounter(&w1);
            if (double(w1.QuadPart - waitT0.QuadPart) * 1000.0 / double(qf.QuadPart) > 100.0) { s_gpuWaitTimeout++; break; }
            YieldProcessor();
        }
        QueryPerformanceCounter(&w1); s_gpuWaitMs += double(w1.QuadPart - waitT0.QuadPart) * 1000.0 / double(qf.QuadPart);
    };
    auto msSince = [&](const LARGE_INTEGER& a) { LARGE_INTEGER b; QueryPerformanceCounter(&b); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(qf.QuadPart); };
    if (g_stereoUpload == 1) {
        // wait for the GPU to finish everything submitted so far (the left eye reads these ring versions)
        if (!g_evt) { D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0}; dev->CreateQuery(&qd, &g_evt); }
        if (g_evt) {
            ctx->End(g_evt); ctx->Flush();
            QueryPerformanceCounter(&waitT0); waitPending = true;
        }
        if (!patchEarly) pollWait();
    }
    // per-eye temporal state: the right eye continues from its own last frame
    HistBeforeReplay(ctx);
    // The game's two previous-frame textures (input of its temporal blend) get the RIGHT eye's previous frames
    // for the replay and the left eye's back afterwards. With the left eye's image there, a small eye offset is
    // blended back to the left view (tests 061/065: no parallax at normal separation, fine at x8).
    const bool probe = g_probeNext; g_probeNext = false; uint32_t pr[8] = {};
    if (probe) { pr[0] = Probe(dev, ctx, g_final); pr[1] = Probe(dev, ctx, g_eye[1]); pr[2] = Probe(dev, ctx, g_prevTex); pr[3] = Probe(dev, ctx, g_prevTexB); }
    bool prevSwapA = g_prevSwapOn && g_prevTex && g_stereoFrames > 0 && g_savePrev[0] && SameSize(g_prevTex, g_eye[1]);
    bool prevSwapB = g_prevSwapOn && g_prevTexB && g_stereoFrames > 1 && g_savePrev[1] && g_eyeR2 && SameSize(g_prevTexB, g_eye[1]);
    if (prevSwapA) { ctx->CopyResource(g_savePrev[0], g_prevTex); ctx->CopyResource(g_prevTex, g_eye[1]); }
    if (prevSwapB) { ctx->CopyResource(g_savePrev[1], g_prevTexB); ctx->CopyResource(g_prevTexB, g_eyeR2); }
    t_replay = true;
    std::unordered_map<std::vector<uint8_t>*, Snap> patched;
    std::unordered_map<ID3D11Resource*, std::vector<uint8_t>*> uploaded;   // ring -> source snapshot now in it
    uint64_t rows = 0;
    bool aborted = false;
    int fSame = 0, fOther = 0; char fNote[400]; size_t fNoteLen = 0; fNote[0] = 0;   // per-frame detail for the capture log
    const bool capLog = g_captureLog.load();
    g_oddOn = capLog && g_groupDiag; g_odd = GroupOdd{}; g_odd.note[0] = 0;
    g_wFrame++; g_wNovel = 0; g_wNoteLen = 0; g_wNoted = 0; g_wNote[0] = 0; if (!capLog && !g_wSeen.empty()) g_wSeen.clear();
    uint64_t c0[14] = { s_groups, s_groupsT, s_relKept, s_posInv, s_posView, s_posCam, s_fam[0], s_fam[1], s_fam[2], s_fam[3], s_fam[4], s_fam[5], s_fam[6], s_fam[7] };
    char fRings[900]; size_t fRingsLen = 0; fRings[0] = 0;
    const uint64_t uv0c = s_groupsUv;
    if (g_stereoUpload == 1) {
        struct Prep { ID3D11Resource* res; Snap src, pat; };
        std::vector<Prep> preps; preps.reserve(frameRing.size());
        LARGE_INTEGER pT0; QueryPerformanceCounter(&pT0);
        for (auto& fr : frameRing) {
            Snap src; for (auto& ex : execs) { for (auto& rs : ex.rings) if (rs.first == fr.first) { src = rs.second; break; } if (src) break; }
            { static uint64_t dseq = 0; static int dn = 0; if (dseq != g_diagSeqNow) { dseq = g_diagSeqNow; dn = 0; } if (g_diagFrame) DiagScan(src, v, dn++); }
            uint64_t rowsBefore = rows, gB = s_groups, tB = s_groupsT;
            Snap pat = Patch(src, v, xf, rows);
            if (capLog && fRingsLen < sizeof(fRings) - 40) fRingsLen += snprintf(fRings + fRingsLen, sizeof(fRings) - fRingsLen, " %04x:%llu/%llu/%llu", unsigned(uintptr_t(fr.first) >> 4) & 0xffff, (unsigned long long)(s_groups - gB), (unsigned long long)(s_groupsT - tB), (unsigned long long)(rows - rowsBefore));
            if (g_testZero) memset(pat->data(), 0, 65536);
            preps.push_back({ fr.first, src, pat });
        }
        s_patchMs += msSince(pT0);
        pollWait();          // StereoPatchEarly: the GPU drew the left eye while the constants were computed
        LARGE_INTEGER uT0; QueryPerformanceCounter(&uT0);
        for (auto& pr : preps) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(pr.res, 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m))) { aborted = true; break; }
            if (!m.pData || !Writable(m.pData, 65536)) { ctx->Unmap(pr.res, 0); s_badMap++; aborted = true; break; }
            if (memcmp(m.pData, pr.src->data(), 65536) == 0) { s_sameMem++; fSame++; }   // is this the memory the game filled?
            else { s_otherMem++; fOther++;
                   if (g_captureLog.load() && fNoteLen < sizeof(fNote) - 80) {
                       const uint8_t* a8 = (const uint8_t*)m.pData; const uint8_t* b8 = pr.src->data(); size_t first = 0, cnt = 0;
                       for (size_t k = 0; k < 65536; k += 16) if (memcmp(a8 + k, b8 + k, 16)) { if (!cnt) first = k; cnt++; }
                       fNoteLen += snprintf(fNote + fNoteLen, sizeof(fNote) - fNoteLen, " ring %p differs in %zu rows from row %zu;", pr.res, cnt, first / 16); } }
            memcpy(m.pData, pr.pat->data(), 65536);
            ctx->Unmap(pr.res, 0);
            s_ringUploads++;
        }
        s_uploadMs += msSince(uT0);
        LARGE_INTEGER eT0; QueryPerformanceCounter(&eT0);
        // diagnostic: at the eye-dump frame run the right-eye pass StereoDumpRepeat times (temporal blending converges)
        static uint64_t firstTickR = GetTickCount64(); static bool repDone = false;
        int reps = 1;
        if (g_stereoDumpAt > 0 && g_dumpRepeat > 1 && !repDone && GetTickCount64() - firstTickR >= uint64_t(g_stereoDumpAt) * 1000) { repDone = true; reps = g_dumpRepeat; LOGI("stereo: dump frame: right-eye pass executed %d times", reps); }
        if (!aborted) for (int rep = 0; rep < reps; ++rep) for (auto& e : execs) {
            if (e.dsv) { ctx->ClearDepthStencilView(e.dsv, e.dsFlags, e.z, e.st); continue; }
            if (e.rtv) { ctx->ClearRenderTargetView(e.rtv, e.col); continue; }
            // A list that never binds a colour target and draws into depth textures of another size than the
            // picture fills shadow maps: the same for both eyes. Running it again with the right eye's constants
            // broke the tree shadows for single frames (the "flash" in the right eye, tests 152-160).
            if (g_skipShadow && IsShadowList(e.tag)) { s_shadowSkipped++; continue; }
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            if (g_vrsImmUsed) VrsImmList(ctx, g_config.foveation && e.tag.colorBinds > 0 && e.tag.sceneBinds == e.tag.colorBinds);
            ctx->ExecuteCommandList(e.cl, FALSE); s_lists++; }
        if (g_vrsImmUsed) VrsImmList(ctx, false);
        s_execMs += msSince(eT0);
    } else
    for (auto& e : execs) {
        if (e.dsv) { ctx->ClearDepthStencilView(e.dsv, e.dsFlags, e.z, e.st); continue; }
        if (e.rtv) { ctx->ClearRenderTargetView(e.rtv, e.col); continue; }
        for (auto& rs : e.rings) {
            auto& ring = g_rings[rs.first];
            if (ring.open) { s_skipOpen++; continue; }       // the game is filling it for the next frame
            auto up = uploaded.find(rs.first);
            if (up != uploaded.end() && up->second == rs.second.get()) continue;
            auto pit = patched.find(rs.second.get());
            if (pit == patched.end()) { if (g_diagFrame) DiagScan(rs.second, v, (int)patched.size()); pit = patched.emplace(rs.second.get(), Patch(rs.second, v, xf, rows)).first; if (g_testZero) memset(pit->second->data(), 0, 65536); }
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(rs.first, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { aborted = true; break; }
            memcpy(m.pData, pit->second->data(), 65536);
            ctx->Unmap(rs.first, 0);
            uploaded[rs.first] = rs.second.get();
            s_ringUploads++;
        }
        if (aborted) break;
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ctx->ExecuteCommandList(e.cl, FALSE);
        s_lists++;
    }
    if (probe) pr[4] = Probe(dev, ctx, g_final);
    if (g_eyeR2) ctx->CopyResource(g_eyeR2, g_eye[1]);     // last frame's right eye becomes "two frames ago"
    ctx->CopyResource(g_eye[1], g_final);
    if (probe) { pr[5] = Probe(dev, ctx, g_eye[1]); D3D11_TEXTURE2D_DESC a1, a2; g_eye[1]->GetDesc(&a1); static_cast<ID3D11Texture2D*>(g_final)->GetDesc(&a2);
        LOGI("probe: F left %08x | right eye before %08x | prev A %08x B %08x (swap %d %d) | F after replay %08x | right eye after %08x | eye %ux%u fmt %d, F %ux%u fmt %d | lists %zu, aborted %d, frames %llu",
             pr[0], pr[1], pr[2], pr[3], prevSwapA ? 1 : 0, prevSwapB ? 1 : 0, pr[4], pr[5], a1.Width, a1.Height, a1.Format, a2.Width, a2.Height, a2.Format, execs.size(), aborted ? 1 : 0, (unsigned long long)g_stereoFrames); }
    if (prevSwapA) ctx->CopyResource(g_prevTex, g_savePrev[0]);
    if (prevSwapB) ctx->CopyResource(g_prevTexB, g_savePrev[1]);
    HistAfterReplay(ctx);
    // F must hold the LEFT eye again: the game copies F to its previous-frame texture at the start of the next
    // frame (input of its temporal passes) - with the right eye there, the left eye converges to the right view
    // (test 056: both eyes showed the same shifted image). Also what the monitor shows.
    ctx->CopyResource(g_final, g_eye[0]);
    g_cleanLeftValid = true;
    // put the game's own data back into every ring we touched (mode 0; in mode 1 the game discards them next frame)
    for (auto& u : uploaded) {
        auto& ring = g_rings[u.first];
        if (ring.open || !ring.snap) continue;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(u.first, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, ring.snap->data(), 65536); ctx->Unmap(u.first, 0); }
    }
    t_replay = false;
    if (g_captureLog.load()) LOGI("replay: %zu entries, %zu rings (%d same memory, %d other), %llu rows, aborted %d, history sampling %d, cam (%.3f %.3f %.3f) offset (%.4f %.4f)%s",
                                 execs.size(), frameRing.size(), fSame, fOther, (unsigned long long)rows, aborted ? 1 : 0, HistSampling() ? 1 : 0, v.cam[0], v.cam[1], v.cam[2], ox, oy, fNote);
    if (g_oddOn) { size_t gone = 0; for (auto it = g_wSeen.begin(); it != g_wSeen.end();) { if (it->second + 1 == g_wFrame) gone++; if (g_wFrame - it->second > 60) it = g_wSeen.erase(it); else ++it; }
        LOGI("replay objects: %d new matrices, %zu seen last frame but not now, %zu known%s", g_wNovel, gone, g_wSeen.size(), g_wNote); }
    if (g_oddOn) LOGI("replay groups: %d odd (skew > 0.02 or scale out of range), worst skew %.4f, scale %.3g..%.3g, largest |t| %.4g%s", g_odd.odd, g_odd.worstSkew, g_odd.minScale, g_odd.maxScale, g_odd.maxT, g_odd.note);
    if (capLog) { char tg[700]; size_t tl = 0; tg[0] = 0;
        for (auto& e : execs) { if (!e.cl) { if (tl < sizeof(tg) - 8) tl += snprintf(tg + tl, sizeof(tg) - tl, " clr"); continue; }
            if (tl < sizeof(tg) - 40) tl += snprintf(tg + tl, sizeof(tg) - tl, " c%u(s%u)/d%u@%ux%u%s", e.tag.colorBinds, e.tag.sceneBinds, e.tag.depthOnlyBinds, e.tag.dw, e.tag.dh, e.tag.mixedDepth ? "m" : ""); }
        LOGI("replay lists (colour binds/depth-only binds@depth size):%s", tg); }
    if (capLog) LOGI("replay patch: groups %llu, prev-frame groups %llu, UV matrices %llu, kept %llu, cam->world %llu, view %llu, cam pos %llu, rows vpx %llu vpy %llu uvx %llu uvy %llu rel %llu %llu %llu %llu, prevVp %d prevCam %d | ring:groups/prev/rows%s",
                     (unsigned long long)(s_groups - c0[0]), (unsigned long long)(s_groupsT - c0[1]), (unsigned long long)(s_groupsUv - uv0c), (unsigned long long)(s_relKept - c0[2]), (unsigned long long)(s_posInv - c0[3]), (unsigned long long)(s_posView - c0[4]), (unsigned long long)(s_posCam - c0[5]),
                     (unsigned long long)(s_fam[0] - c0[6]), (unsigned long long)(s_fam[1] - c0[7]), (unsigned long long)(s_fam[2] - c0[8]), (unsigned long long)(s_fam[3] - c0[9]), (unsigned long long)(s_fam[4] - c0[10]), (unsigned long long)(s_fam[5] - c0[11]), (unsigned long long)(s_fam[6] - c0[12]), (unsigned long long)(s_fam[7] - c0[13]),
                     g_prevVpOk ? 1 : 0, g_prevCamOk ? 1 : 0, fRings);
    s_rowsPatched += rows; s_replays++;
    g_stereoFrames++;
    QueryPerformanceCounter(&t1);
    double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(qf.QuadPart);
    s_ms += ms; if (ms > s_msMax) s_msMax = ms;
    static uint64_t firstTick = GetTickCount64(); static bool dumped = false;
    if (g_dumpKey.exchange(false)) {   // F11: numbered, reduced dumps the user can send (both eyes + UI colour/alpha)
        static int nDump = 0; wchar_t tag[32]; swprintf(tag, 32, L"dump%02d_", ++nDump);
        D3D11_TEXTURE2D_DESC ed; g_eye[0]->GetDesc(&ed);
        g_dumpTag = tag; g_dumpStep = ed.Width > 2400 ? 3 : (ed.Width > 1400 ? 2 : 1);
        DumpEyes(dev, ctx); WwmHudDump(dev, ctx);
        g_dumpTag.clear(); g_dumpStep = 1;
        LOGI("F11: dump %d written (dump%02d_eye_left/right.bmp, dump%02d_hud_color/alpha.bmp in the mod folder)", nDump, nDump, nDump);
    }
    testHooks();
    if (g_stereoDumpAt > 0 && !dumped && GetTickCount64() - firstTick >= uint64_t(g_stereoDumpAt) * 1000) { dumped = true; DumpEyes(dev, ctx); WwmHudDump(dev, ctx);
        LOGI("stereo: %s", UpscalerModules().c_str()); }
    {   // which upscaler libraries the game has loaded: at the first replay, and again whenever the answer changes
        // (a temporal upscaler keeps its own history inside its library - the per-eye history swap cannot reach it)
        static uint64_t n = 0; static std::string last;
        if (n++ % 600 == 5) { std::string u = UpscalerModules(); if (u != last) { last = u; LOGI("stereo: %s", u.c_str()); } }
    }
    if (g_stereoFrames == 1) LOGI("stereo: first replay: %zu lists, %llu rows patched, P00 %.3f P11 %.3f, eye offset (%.4f, %.4f), %s, %.2f ms",
                                  execs.size(), (unsigned long long)rows, v.p00, v.p11, ox, oy, tracked ? "head-tracked" : "flat", ms);
    if (tracked && g_config.activeMode == Config::Native) XrPublishStereo(g_eye[0], g_eye[1], hf, hud);
    ctx->Release(); dev->Release();
}

std::string UpscalerModules() {
    std::string mods;
    for (const char* m : {"nvngx.dll", "_nvngx.dll", "nvngx_dlss.dll", "nvngx_dlssd.dll", "nvngx_dlssg.dll", "sl.interposer.dll", "sl.dlss.dll", "sl.dlss_g.dll", "sl.common.dll",
                          "libxess.dll", "libxess_dx11.dll", "ffx_fsr2_api_x64.dll", "ffx_fsr2_api_dx11_x64.dll", "ffx_fsr3upscaler_x64.dll", "amd_fidelityfx_dx11.dll", "amd_fidelityfx_dx12.dll",
                          "NRD.dll", "GFSDK_Aftermath_Lib.x64.dll"})
        if (GetModuleHandleA(m)) { mods += m; mods += ' '; }
    return "upscaler / helper libraries loaded by the game: " + (mods.empty() ? std::string("none") : mods);
}
void StereoBackbufferSize(uint32_t& w, uint32_t& h) { w = g_scW; h = g_scH; }

void StereoAfterPresent(IDXGISwapChain* sc) {
    {   // the UI target starts every frame transparent (the lists no longer clear it themselves)
        ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
        if (WwmHudOn() && SUCCEEDED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) && dev) {
            dev->GetImmediateContext(&ctx);
            if (ctx) { std::lock_guard<std::recursive_mutex> lk(g_immLock); bool was = t_replay; t_replay = true; WwmHudClear(ctx); t_replay = was; ctx->Release(); }
            dev->Release();
        }
    }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
        D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d); g_scW = d.Width; g_scH = d.Height;
        g_backbuffer = bb; bb->Release();
    }
}

void StereoReport(char* buf, size_t size) {
    if (!g_stereoOn) { snprintf(buf, size, "stereo: off"); return; }
    double n = s_replays ? double(s_replays) : 1.0;
    int used = snprintf(buf, size, "stereo: %llu/%llu frames replayed, no view %llu, %.1f lists/frame, %.1f ring uploads/frame, %.1f rows/frame, open-skip %llu, bad xf %llu, replay %.2f ms avg %.2f max",
             (unsigned long long)s_replays, (unsigned long long)s_frames, (unsigned long long)s_noView, double(s_lists) / n, double(s_ringUploads) / n,
             double(s_rowsPatched) / n, (unsigned long long)s_skipOpen, (unsigned long long)s_badXf, s_ms / n, s_msMax);
    if (s_originFrames && used > 0 && size_t(used) + 80 < size) { used += snprintf(buf + used, size - used, " | origin camera (no replay, mono): %llu frames", (unsigned long long)s_originFrames); s_originFrames = 0; }
    if (s_extraSkip && used > 0 && size_t(used) + 80 < size) { used += snprintf(buf + used, size - used, " | frames with the extra origin camera (not shown): %llu", (unsigned long long)s_extraSkip); s_extraSkip = 0; }
    if (s_shadowSkipped && used > 0 && size_t(used) + 80 < size) { used += snprintf(buf + used, size - used, " | shadow-only lists not replayed: %.1f/frame", double(s_shadowSkipped) / n); s_shadowSkipped = 0; }
    if (s_viewFallback && used > 0 && size_t(used) + 80 < size) { used += snprintf(buf + used, size - used, " | camera not at the head position: %llu frames", (unsigned long long)s_viewFallback); s_viewFallback = 0; }
    if (used > 0 && size_t(used) < size)
        snprintf(buf + used, size - used, " | NO_OVERWRITE map = game memory: %llu yes, %llu no | test shift: %llu rings, %llu rows | game clears: %llu depth + %llu target on the immediate context, %llu depth on deferred | bad ring maps %llu | stale-ring skips %llu, GPU wait %.2f ms avg (%llu timeouts) | World*ViewProj matrices %llu (+%llu previous-frame, %llu unused) | view search: %llu by head position (%llu by scale), %llu frames without rings, %llu ring scans, c20 hits %llu, rejected c19 %llu, P %llu, W %llu, rel %llu, uv %llu; last (%.4g %.4g %.4g | %.6g %.6g %.4g | %.6g %.6g)",
                 (unsigned long long)s_sameMem, (unsigned long long)s_otherMem, (unsigned long long)s_testRings, (unsigned long long)s_testRows, (unsigned long long)s_immDsClears.exchange(0), (unsigned long long)s_immRtClears.exchange(0), (unsigned long long)s_defDsClears.exchange(0), (unsigned long long)s_badMap, (unsigned long long)s_skipStale, s_gpuWaitMs / n, (unsigned long long)s_gpuWaitTimeout, (unsigned long long)s_groups, (unsigned long long)s_groupsT, (unsigned long long)s_groupsUv, (unsigned long long)s_fvHead, (unsigned long long)s_fvHeadScale, (unsigned long long)s_noRingFrames, (unsigned long long)s_fvRings, (unsigned long long)s_fvC20, (unsigned long long)s_fvC19, (unsigned long long)s_fvP, (unsigned long long)s_fvW3,
                 (unsigned long long)s_fvRel, (unsigned long long)s_fvUv, s_fvLast[0], s_fvLast[1], s_fvLast[2], s_fvLast[3], s_fvLast[4], s_fvLast[5], s_fvLast[6], s_fvLast[7]);
    { size_t l = strlen(buf); if (l + 220 < size) snprintf(buf + l, size - l, " | camera position fix: %llu frames (%llu skipped: origin camera or no offset; %llu list executions without view), %llu rings, %llu values, last offset %.3f", (unsigned long long)s_fixFrames, (unsigned long long)s_fixSkipped, (unsigned long long)s_fixNoView, (unsigned long long)s_fixRings, (unsigned long long)s_fixTriples, s_fixLastDelta); s_fixFrames = s_fixNoView = s_fixRings = s_fixTriples = s_fixSkipped = 0; }
    if (g_posDiag) { size_t l = strlen(buf); if (l + 120 < size) snprintf(buf + l, size - l, " | posdiag: %llu game-position triples, %llu head-position, %llu head-offset", (unsigned long long)s_diagG, (unsigned long long)s_diagH, (unsigned long long)s_diagDelta); s_diagG = s_diagH = s_diagDelta = 0; }
    { size_t l = strlen(buf); if (l + 140 < size) snprintf(buf + l, size - l, " | position patches: %llu camera->world, %llu view, %llu position, %llu camera-relative VP kept", (unsigned long long)s_posInv, (unsigned long long)s_posView, (unsigned long long)s_posCam, (unsigned long long)s_relKept); }
    { size_t l = strlen(buf); if (l + 160 < size) { double n = s_replays ? double(s_replays) : 1.0; snprintf(buf + l, size - l, " | right eye CPU: patch %.2f ms, upload %.2f ms, lists %.2f ms avg (patch during the GPU wait: %d)", s_patchMs / n, s_uploadMs / n, s_execMs / n, g_patchEarly); } }
    if (s_afr[0] + s_afr[1]) { size_t l = strlen(buf); if (l + 80 < size) snprintf(buf + l, size - l, " | AFR: %llu left-eye frames, %llu right-eye frames", (unsigned long long)s_afr[0], (unsigned long long)s_afr[1]); s_afr[0] = s_afr[1] = 0; }
    s_patchMs = s_uploadMs = s_execMs = 0;
    s_groups = s_groupsT = s_groupsUv = 0; s_posInv = s_posView = s_posCam = s_relKept = 0; s_testRows = s_testRings = 0; s_sameMem = s_otherMem = 0; s_fvHeadScale = 0; s_skipStale = s_gpuWaitTimeout = 0; s_gpuWaitMs = 0; s_fvHead = s_noRingFrames = s_fvRings = s_fvC20 = s_fvC19 = s_fvP = s_fvW3 = s_fvRel = s_fvUv = 0;
    s_replays = s_frames = s_noView = s_lists = s_ringUploads = s_rowsPatched = s_skipOpen = s_badXf = 0; s_ms = s_msMax = 0;
}
} // namespace so6vr
