// Fast AER (RenderMode = FastAER): stereo reconstruction on top of alternate-eye rendering.
//
// The game draws ONE eye per frame (as in AFR), but the headset gets BOTH eyes every frame, of the same moment: the eye
// that was not drawn is rebuilt from this frame's picture and depth. Each eye is new at the game's full frame rate at
// about the cost of drawing one.
//
// The method is the "AER-infill" stereo reconstruction of GOTGVR 0.7.x (recon.cpp, GPL v3; guide: Stereo_Recon_v2):
//   1 forward: every depth pixel of the drawn eye -> the other eye's image, the nearest kept (atomic min) - a map of
//     what the other eye sees and how far away it is;
//   2 resolve: each pixel of the other eye takes the drawn picture at the place its point shows there. Where nothing
//     landed (behind close objects, and the strip at the eye's outer edge) the pixel comes from that eye's OWN last
//     real frame - it was drawn one frame ago from that eye's position, so it shows what is hidden from the drawn eye
//     now. Each history pixel is placed with its own depth and taken only when it is not nearer than the gap's
//     background. Where the history has nothing either, the background beside the gap is mirrored into it.
// This file is written for this mod (Messiah, the DX12 bridge); the shader functions Depth01, SampleSharp, the gap
// search and the history placement follow recon.cpp. Not ported (yet): edge pixels that follow their colour, the
// background memory / matched patches, the low-frequency match, the per-eye temporal resolve.
//
// What this mod already has and the reference had to work for: the UI is its own layer here (dx12_bridge.cpp, the
// frame arrives without UI), both eyes use the same centred frustum (SymmetricFov), and the per-view constants give
// the frame's exact view-projection.
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <openxr/openxr.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include "log.h"
#include "config.h"
#include "head_tracking.h"
#include "mod_paths.h"

namespace so6vr {

bool D12FrameView(float cam[3], float vp[16]);
bool D12DepthTake(ID3D11Texture2D** t, unsigned* w, unsigned* h, int* decode);
extern float g_headWorldScale; extern int g_symmetricFov;
int g_aerDebug = 0;        // config FastAerDebug: 1 = tint (orange: mirrored background, blue: the eye's own last frame, red: nothing found)
int g_aerHistory = 1;      // config FastAerHistory: 0 = never use the eye's own last frame (test)
int g_aerSeamless = 1;     // config FastAerSeamless: the seamless-edges pass
float g_aerReach = 96.f;   // config FastAerGapReach: how far a gap looks sideways for a surface (px at 1920)

namespace {

template <typename T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

const char* kHlsl = R"(
#pragma pack_matrix(row_major)
cbuffer C : register(b0) {
    float4x4 DepthToOther;   // drawn picture's clip -> other eye's clip
    float4x4 OtherToDrawn;   // other eye's clip -> drawn picture's clip
    float4x4 OtherToHist;    // other eye's clip now -> clip of that eye's own last real frame
    float4x4 HistToOther;
    float4 DSize;            // depth / key map: w, h, 1/w, 1/h
    float4 OSize;            // eye picture: w, h, 1/w, 1/h
    float4 Zd;               // drawn eye: ndc depth = x + y / w; z = how the depth bytes are read (0 float, 1 24-bit, 2 16-bit)
    float4 Zo;               // other eye: the same x, y; z = gap reach (key cells); w = 1: the eye's own last frame is usable
    float4 Zh;               // history: x, y; z = its depth's byte format; w unused
    float4 Opt;              // x = debug tint; y, z = history depth size
};
static const uint NONE = 0xFFFFFFFF;
float Depth01(float4 v, float fx) {
    uint4 b = (uint4)round(saturate(v) * 255.0);
    uint raw = (b.x & 0xFFu) | ((b.y & 0xFFu) << 8);
    if (fx < 1.5) raw |= ((b.z & 0xFFu) << 16) | ((b.w & 0xFFu) << 24);
    if (fx < 0.5) return asfloat(raw);
    if (fx < 1.5) return float(raw & 0xFFFFFF) * (1.0 / 16777215.0);
    return float(raw & 0xFFFF) * (1.0 / 65535.0);
}
float WOf(float d, float2 z) { float q = d - z.x; return abs(q) > 1e-12 ? min(abs(z.y / q), 1e7) : 1e7; }

// ---- pass 1 (eye size): forward. The depth can be smaller than the picture (an upscaler), and edge pixels are
// anti-aliased: object colour, often with the background's depth. Moved with the wrong depth they are left behind as a
// copy of the object's outline, and thin things (a bow, hair) come apart. So each picture pixel takes, at a depth
// step, the depth of the neighbouring depth cell whose colour is closest to its own (after recon.cpp 0.6.71 "edge
// pixels follow their colour"); inside a surface the depth is interpolated.
float WCell(Texture2D<float4> dep, int2 c) { return WOf(Depth01(dep.Load(int3(clamp(c, int2(0, 0), int2(DSize.xy) - 1), 0)), Zd.z), Zd.xy); }
// the distance of picture pixel p (and the nearest distance around it)
float PickW(Texture2D<float4> pic, Texture2D<float4> dep, SamplerState sm, int2 p, out float nmin) {
    float2 uv = (float2(p) + 0.5) * OSize.zw;
    int2 c0 = int2(uv * DSize.xy);
    float wn[9]; float nmax = 0; nmin = 1e30;
    [unroll] for (int i = 0; i < 9; i++) { wn[i] = WCell(dep, c0 + int2(i % 3 - 1, i / 3 - 1)); nmin = min(nmin, wn[i]); nmax = max(nmax, wn[i]); }
    if (nmax > nmin * 1.08) {
        float3 cc = pic.Load(int3(p, 0)).rgb; float best = 1e9, w = wn[4];
        [unroll] for (int j = 0; j < 9; j++) {
            float3 cn = pic.SampleLevel(sm, (float2(c0 + int2(j % 3 - 1, j / 3 - 1)) + 0.5) * DSize.zw, 0).rgb;
            float3 d3 = abs(cc - cn); float d = d3.x + d3.y + d3.z + (j == 4 ? 0.0 : 0.01);
            if (d < best) { best = d; w = wn[j]; }
        }
        return w;
    }
    // inside a surface: 1 / distance is linear on screen
    float2 dp = uv * DSize.xy - 0.5; int2 b = int2(floor(dp)); float2 f = dp - floor(dp);
    float iw = lerp(lerp(1.0 / WCell(dep, b), 1.0 / WCell(dep, b + int2(1, 0)), f.x), lerp(1.0 / WCell(dep, b + int2(0, 1)), 1.0 / WCell(dep, b + int2(1, 1)), f.x), f.y);
    return 1.0 / max(iw, 1e-7);
}
Texture2D<float4> DepthIn : register(t0);
Texture2D<float4> FwdScene : register(t1);
RWTexture2D<uint> Nearest : register(u0);
SamplerState FwdBil : register(s0);
[numthreads(8, 8, 1)] void forward(uint3 t : SV_DispatchThreadID) {
    if (t.x >= (uint)OSize.x || t.y >= (uint)OSize.y) return;
    float2 uv = (float2(t.xy) + 0.5) * OSize.zw;
    float nm; float w = PickW(FwdScene, DepthIn, FwdBil, int2(t.xy), nm);
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float4 oc = mul(DepthToOther, float4(ndc * w, Zd.x * w + Zd.y, w));
    if (oc.w <= 1e-6) return;
    float2 px = (oc.xy / oc.w * float2(0.5, -0.5) + 0.5) * OSize.xy;
    // lowest bit of the key: 0 = the drawn picture has something clearly nearer right beside this pixel (the seam pass
    // looks at those again; of equal distances the marked one wins)
    uint key = (asuint(min(oc.w, 1e7)) & 0xFFFFFFFEu) | (nm < w * 0.75 ? 0u : 1u); uint was;
    int2 q0 = int2(floor(px - 0.5));
    [unroll] for (int k = 0; k < 4; k++) {
        int2 q = q0 + int2(k & 1, k >> 1);
        if (q.x >= 0 && q.y >= 0 && q.x < (int)OSize.x && q.y < (int)OSize.y) InterlockedMin(Nearest[q], key, was);
    }
}

// ---- pass 2 (eye size): every pixel of the other eye
Texture2D<uint> NearestIn : register(t0);
Texture2D<float4> Scene : register(t1);       // the drawn eye (no UI)
Texture2D<float4> Hist : register(t2);        // this eye's own last real frame (no UI)
Texture2D<float4> HistDepth : register(t3);   // and its depth (bytes)
Texture2D<float4> DepthNow : register(t4);    // the drawn eye's depth (bytes)
RWTexture2D<float4> Result : register(u0);
SamplerState Bil : register(s0);
uint NearAt(int2 q) { return (q.x < 0 || q.y < 0 || q.x >= (int)OSize.x || q.y >= (int)OSize.y) ? NONE : NearestIn.Load(int3(q, 0)); }
float2 ClipUv(float4 c) { return c.xy / c.w * float2(0.5, -0.5) + 0.5; }
bool Inside(float2 u) { return u.x >= 0.0 && u.y >= 0.0 && u.x <= 1.0 && u.y <= 1.0; }
float4 PointAt(float2 uv, float w, float2 z) { return float4((uv * float2(2, -2) + float2(-1, 1)) * w, z.x * w + z.y, w); }
bool DrawnUv(float2 uv, float w, out float2 su) {
    float4 c = mul(OtherToDrawn, PointAt(uv, w, Zo.xy)); su = float2(-1, -1);
    if (c.w <= 1e-6) return false;
    su = ClipUv(c); return Inside(su);
}
// Catmull-Rom with 5 bilinear taps, clamped to the 2 x 2 texels around (recon.cpp 0.6.75): sharp like the source
float4 SampleSharp(Texture2D<float4> tx, float2 uv) {
    uint sw, sh; tx.GetDimensions(sw, sh); float2 ts = float2(sw, sh);
    float2 sp = uv * ts, tp = floor(sp - 0.5) + 0.5, f = sp - tp;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f), w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2, o12 = w2 / max(w12, 1e-6);
    float2 t0 = (tp - 1.0) / ts, t3 = (tp + 2.0) / ts, t12 = (tp + o12) / ts;
    float wc = w12.x * w12.y, wl = w0.x * w12.y, wr = w3.x * w12.y, wt = w12.x * w0.y, wb = w12.x * w3.y;
    float4 r = (tx.SampleLevel(Bil, t12, 0) * wc + tx.SampleLevel(Bil, float2(t0.x, t12.y), 0) * wl +
                tx.SampleLevel(Bil, float2(t3.x, t12.y), 0) * wr + tx.SampleLevel(Bil, float2(t12.x, t0.y), 0) * wt +
                tx.SampleLevel(Bil, float2(t12.x, t3.y), 0) * wb) / (wc + wl + wr + wt + wb);
    int2 q = clamp(int2(tp - 0.5), int2(0, 0), int2(sw, sh) - 2);
    float4 a = tx.Load(int3(q, 0)), b = tx.Load(int3(q + int2(1, 0), 0)), c = tx.Load(int3(q + int2(0, 1), 0)), d = tx.Load(int3(q + int2(1, 1), 0));
    return clamp(r, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}
// This eye's own last real frame at this pixel. Each history pixel is placed with its OWN depth: take the history depth
// at the guess, project that point into this eye now, move the guess by the miss (recon.cpp 0.6.80 / 0.7.07 / 0.7.39).
// hw = the distance of what the history shows there.
bool HistSample(float2 uv, float dist, out float3 c, out float hw) {
    c = 0; hw = 0;
    if (Zo.w < 0.5) return false;
    float4 hc = mul(OtherToHist, PointAt(uv, dist, Zo.xy));
    if (hc.w <= 1e-6) return false;
    float2 hu = ClipUv(hc);
    [unroll] for (int it = 0; it < 4; it++) {
        if (!Inside(hu)) return false;
        float hd = Depth01(HistDepth.Load(int3(min(int2(hu * Opt.yz), int2(Opt.yz) - 1), 0)), Zh.z);
        float4 oc2 = mul(HistToOther, PointAt(hu, WOf(hd, Zh.xy), Zh.xy));
        if (oc2.w <= 1e-6) return false;
        float2 miss = uv - ClipUv(oc2);
        if (length(miss * OSize.xy) < 0.75) { hw = oc2.w; c = SampleSharp(Hist, hu).rgb; return true; }
        hu += miss;
    }
    return false;
}
bool CellColour(int2 k, out float3 col, out float w) {   // the drawn picture at key cell k, at the cell's own distance
    col = 0; w = 0; uint kk = NearAt(k); if (kk == NONE) return false;
    w = asfloat(kk); float2 su;
    if (!DrawnUv((float2(k) + 0.5) * OSize.zw, w, su)) return false;
    col = Scene.SampleLevel(Bil, su, 0).rgb; return true;
}
[numthreads(8, 8, 1)] void resolve(uint3 t : SV_DispatchThreadID) {
    if (t.x >= (uint)OSize.x || t.y >= (uint)OSize.y) return;
    float2 uv = (float2(t.xy) + 0.5) * OSize.zw;
    int2 kp = int2(t.xy);
    uint k = NearAt(kp);
    float3 col = 0; int kind = 3; float dist = 1e7; bool have = false, gapDist = false; float2 su;
    int bgDir = 0, bgDist = 0;
    if (k != NONE) {
        dist = asfloat(k); gapDist = true;
        if (DrawnUv(uv, dist, su)) { col = SampleSharp(Scene, su).rgb; kind = 0; have = true; }
    } else {
        // nothing landed here: the nearest surface on each side along the row (the eyes are side by side)
        uint kl = NONE, kr = NONE; int reach = (int)Zo.z, stride = max(1, (int)((uint)reach / 24u)), i = 1, firstL = 0, firstR = 0;
        [loop] for (; i <= reach && (kl == NONE || kr == NONE); i += (i < 4 ? 1 : stride)) {
            if (kl == NONE) { kl = NearAt(kp - int2(i, 0)); firstL = i; }
            if (kr == NONE) { kr = NearAt(kp + int2(i, 0)); firstR = i; }
        }
        if (kl != NONE && kr != NONE) {
            float dl = asfloat(kl), dr = asfloat(kr);
            if (firstL + firstR <= 6 && abs(dl - dr) <= 0.03 * min(dl, dr)) {   // a crack in one surface
                dist = 0.5 * (dl + dr); gapDist = true;
                if (DrawnUv(uv, dist, su)) { col = SampleSharp(Scene, su).rgb; kind = 0; have = true; }
            } else { bgDir = dl >= dr ? -1 : 1; bgDist = dl >= dr ? firstL : firstR; dist = max(dl, dr); gapDist = true; }   // the deeper side is the background
        } else if (kl != NONE || kr != NONE) {
            bgDir = kl != NONE ? -1 : 1; bgDist = kl != NONE ? firstL : firstR; dist = asfloat(kl != NONE ? kl : kr); gapDist = true;
        }
    }
    if (!have) {
        // this eye's own last real frame
        float3 hc; float hw;
        if (HistSample(uv, dist, hc, hw) && (!gapDist || hw >= dist * 0.85)) { col = hc; kind = 2; have = true; }
        if (!have && bgDir != 0) {   // the background beside the gap, mirrored into it
            float3 c; float w;
            if (CellColour(kp + int2(bgDir * (2 * bgDist - 1), 0), c, w) && w >= dist * 0.9) { col = c; kind = 1; have = true; }
            else if (CellColour(kp + int2(bgDir * bgDist, 0), c, w)) { col = c; kind = 1; have = true; }
        }
        if (!have) { col = Scene.SampleLevel(Bil, uv, 0).rgb; kind = 3; }
    }
    if (Opt.x > 0.5) {
        float3 tint = kind == 1 ? float3(1, 0.45, 0) : kind == 2 ? float3(0.1, 0.4, 1) : kind == 3 ? float3(1, 0, 0) : col;
        col = lerp(col, tint, 0.6);
    }
    if (Opt.x > 1.5) { float g = sqrt(saturate(1.5 / dist)); col = k == NONE ? float3(0.5, 0, 0) : float3(g, g, g); }   // debug 2: what the forward pass put here (distance; red = nothing)
    Result[t.xy] = float4(col, 1);
}

// ---- pass 3 (eye size): seamless infill edges - a pass of its own right after the resolve, same bindings (GOTGVR
// 0.7.40 rule: never grow the resolve - it runs on every pixel; this one leaves at once on all but a few per cent).
// It looks again at
//  (a) narrow holes with the same surface on both sides, which the resolve filled from the drawn picture as a crack in
//      that surface: when the drawn eye has something nearer at that place (a strand, a pole, a bow), the hole is the
//      strip that thing HID - the copy drew a second thin object. -> this eye's last frame, else the surface's own
//      colours from both sides, blended across the strip;
//  (b) seen pixels beside a hole: they carry the drawn eye's edge mix (anti-aliasing, the upscaler's edge) - a thin
//      outline along every infill edge. -> this eye's last frame when it shows the same surface (5 %), else the same
//      surface a band further away from the hole (works while panning, when the history does not line up);
//  (c) seen pixels the forward pass marked (something clearly nearer beside their source): when the drawn picture
//      shows the nearer thing at their source, the pixel is a copy of that thing's colour in the gap beside it.
bool HiddenInDrawn(float2 su, float wPoint) {
    int2 q = min(int2(su * DSize.xy), int2(DSize.xy) - 1);
    [unroll] for (int i = -1; i <= 1; i++) if (WCell(DepthNow, q + int2(i, 0)) < wPoint * 0.85) return true;
    return false;
}
bool HoleBeside(int2 q) { return NearAt(q + int2(1, 0)) == NONE || NearAt(q - int2(1, 0)) == NONE || NearAt(q + int2(0, 1)) == NONE || NearAt(q - int2(0, 1)) == NONE; }
[numthreads(8, 8, 1)] void seamfix(uint3 t : SV_DispatchThreadID) {
    if (t.x >= (uint)OSize.x || t.y >= (uint)OSize.y) return;
    int2 kp = int2(t.xy);
    uint key = NearAt(kp);
    uint kL = NearAt(kp - int2(1, 0)), kR = NearAt(kp + int2(1, 0)), kU = NearAt(kp - int2(0, 1)), kD = NearAt(kp + int2(0, 1));
    bool hole = key == NONE;
    bool seam = !hole && (kL == NONE || kR == NONE || kU == NONE || kD == NONE);
    bool marked = !hole && (key & 1u) == 0u;
    if (!hole && !seam && !marked) return;
    float2 uv = (float2(t.xy) + 0.5) * OSize.zw;
    float3 col = 0; int how = 0;   // 1 the eye's last frame, 2 from the drawn picture
    if (hole) {
        uint kl = NONE, kr = NONE; int fl = 0, fr = 0;
        [unroll] for (int i = 1; i <= 5; i++) {
            if (kl == NONE) { kl = NearAt(kp - int2(i, 0)); fl = i; }
            if (kr == NONE) { kr = NearAt(kp + int2(i, 0)); fr = i; }
        }
        if (kl == NONE || kr == NONE || fl + fr > 6) return;
        float dl = asfloat(kl), dr = asfloat(kr);
        if (abs(dl - dr) > 0.03 * min(dl, dr)) return;
        float dist = 0.5 * (dl + dr); float2 su;
        float4 dc = mul(OtherToDrawn, PointAt(uv, dist, Zo.xy));
        if (dc.w <= 1e-6) return;
        su = ClipUv(dc);
        if (!Inside(su) || !HiddenInDrawn(su, dc.w)) return;
        float3 hc; float hw;
        if (HistSample(uv, dist, hc, hw) && hw >= dist * 0.85) { col = hc; how = 1; }
        else {
            float3 cl, cr; float wl, wr;
            bool okL = CellColour(kp - int2(fl, 0), cl, wl), okR = CellColour(kp + int2(fr, 0), cr, wr);
            if (!okL && !okR) return;
            if (!okL) cl = cr; if (!okR) cr = cl;
            col = lerp(cl, cr, (float)fl / (float)max(fl + fr, 1)); how = 2;
        }
    } else {
        float dist = asfloat(key); float2 su;
        if (!DrawnUv(uv, dist, su)) return;
        int hidden = 0;
        if (marked) {
            float nm; float ws = PickW(Scene, DepthNow, Bil, min(int2(su * OSize.xy), int2(OSize.xy) - 1), nm);
            if (ws < dist * 0.9) hidden = 2; else if (nm < dist * 0.75) hidden = 1;
        }
        if (!seam && hidden == 0) return;
        float3 hc; float hw;
        if (HistSample(uv, dist, hc, hw) && (hidden != 0 ? hw >= dist * 0.85 : abs(hw - dist) <= 0.05 * dist)) { col = hc; how = 1; }
        else if (seam || hidden == 2) {
            // the same surface a band further AWAY from the hole, in the drawn picture, at this pixel's own place
            // (recon.cpp 0.7.53). A marked pixel that is no seam looks to both sides.
            int band = max(1, (int)(Opt.w + 0.5));
            int2 away = int2((kL == NONE ? 1 : 0) - (kR == NONE ? 1 : 0), (kU == NONE ? 1 : 0) - (kD == NONE ? 1 : 0));
            [unroll] for (int side = 0; side < 2; side++) {
                if (how != 0) continue;
                int2 dir = seam ? away : int2(side == 0 ? 1 : -1, 0);
                if ((dir.x == 0 && dir.y == 0) || (seam && side == 1)) continue;
                bool blocked = false;
                [unroll] for (int s = 1; s <= 8; s++) {
                    if (how != 0 || blocked || s > band + 3) continue;
                    int2 q = kp + dir * s; uint kq = NearAt(q);
                    if (kq == NONE || abs(asfloat(kq) - dist) > 0.03 * dist) { blocked = true; continue; }
                    if (s < band || (kq & 1u) == 0u || HoleBeside(q)) continue;
                    float2 sq;
                    if (DrawnUv(uv + float2(dir * s) * OSize.zw, asfloat(kq), sq)) { col = SampleSharp(Scene, sq).rgb; how = 2; }
                }
            }
        }
    }
    if (how == 0) return;
    if (Opt.x > 0.5 && Opt.x < 1.5) col = lerp(col, how == 1 ? float3(0.1, 1, 0.3) : float3(1, 1, 0), 0.6);   // debug 1: green = seam from the last frame, yellow = from a band away
    if (Opt.x > 1.5) return;
    Result[t.xy] = float4(col, 1);
}
)";

struct Cb { float depthToOther[16], otherToDrawn[16], otherToHist[16], histToOther[16]; float dSize[4], oSize[4], zd[4], zo[4], zh[4], opt[4]; };

ID3D11Device* g_dev = nullptr; bool g_failed = false;
ID3D11ComputeShader* g_csFwd = nullptr; ID3D11ComputeShader* g_csRes = nullptr; ID3D11ComputeShader* g_csSeam = nullptr; ID3D11Buffer* g_cb = nullptr; ID3D11SamplerState* g_samp = nullptr;
struct Tex { ID3D11Texture2D* t = nullptr; ID3D11ShaderResourceView* srv = nullptr; ID3D11UnorderedAccessView* uav = nullptr; UINT w = 0, h = 0; DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN; };
Tex g_nearest, g_result;
struct Eye {
    Tex depth; ID3D11Texture2D* colTex = nullptr; ID3D11ShaderResourceView* colSrv = nullptr;
    double vp[16]; double cam[3]; double zx = 0, zy = 0; int decode = 0; uint64_t call = 0; ULONGLONG tick = 0; bool ok = false; UINT cw = 0, ch = 0;
};
Eye g_eye[2];
uint64_t g_call = 0;
std::atomic<uint64_t> s_made{0}, s_noView{0}, s_noDepth{0}, s_hist{0};
double s_cpuMs = 0;
std::atomic<uint64_t> s_seam{0};
// GPU time per pass: timestamps around the passes, read back a few frames later (never waited for)
struct QSet { ID3D11Query* dis = nullptr; ID3D11Query* ts[4] = {}; bool open = false, pending = false; };
QSet g_q[4]; unsigned g_qi = 0; double s_gpuMs[3] = {}; uint64_t s_gpuN = 0;
void Stamp(ID3D11DeviceContext* c, int i) {
    QSet& q = g_q[g_qi & 3];
    if (i == 0) {
        // collect what is ready
        for (auto& o : g_q) if (o.pending) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{}; UINT64 t[4] = {};
            if (c->GetData(o.dis, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
            bool all = true; for (int k = 0; k < 4; ++k) if (c->GetData(o.ts[k], &t[k], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) all = false;
            if (!all) continue;
            o.pending = false;
            if (!dj.Disjoint && dj.Frequency) { for (int k = 0; k < 3; ++k) s_gpuMs[k] += double(t[k + 1] - t[k]) * 1000.0 / double(dj.Frequency); s_gpuN++; }
        }
        if (q.pending) { q.open = false; return; }   // still waiting for this one: no timing this frame
        if (!q.dis) {
            D3D11_QUERY_DESC d{}; d.Query = D3D11_QUERY_TIMESTAMP_DISJOINT; g_dev->CreateQuery(&d, &q.dis);
            d.Query = D3D11_QUERY_TIMESTAMP; for (auto& x : q.ts) g_dev->CreateQuery(&d, &x);
        }
        if (!q.dis || !q.ts[3]) { q.open = false; return; }
        c->Begin(q.dis); q.open = true;
    }
    if (!q.open) return;
    c->End(q.ts[i]);
    if (i == 3) { c->End(q.dis); q.open = false; q.pending = true; g_qi++; }
}

bool MakeTex(Tex& x, UINT w, UINT h, DXGI_FORMAT f, bool uav, const char* what) {
    if (x.t && x.w == w && x.h == h && x.f == f) return true;
    Rel(x.uav); Rel(x.srv); Rel(x.t);
    D3D11_TEXTURE2D_DESC d{}; d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = f; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    if (FAILED(g_dev->CreateTexture2D(&d, nullptr, &x.t)) || FAILED(g_dev->CreateShaderResourceView(x.t, nullptr, &x.srv)) ||
        (uav && FAILED(g_dev->CreateUnorderedAccessView(x.t, nullptr, &x.uav)))) { LOGE("fast aer: texture '%s' %ux%u format %d failed", what, w, h, (int)f); Rel(x.uav); Rel(x.srv); Rel(x.t); return false; }
    x.w = w; x.h = h; x.f = f;
    LOGI("fast aer: %s %ux%u", what, w, h);
    return true;
}
bool Init(ID3D11Device* dev) {
    if (g_csRes) return true;
    if (g_failed) return false;
    g_failed = true; g_dev = dev;
    auto compile = [&](const char* entry, ID3D11ComputeShader** out) {
        ID3DBlob* code = nullptr; ID3DBlob* err = nullptr;
        HRESULT hr = D3DCompile(kHlsl, strlen(kHlsl), "fast_aer", nullptr, nullptr, entry, "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (FAILED(hr)) { LOGE("fast aer: shader %s: %s", entry, err ? (const char*)err->GetBufferPointer() : "?"); if (err) err->Release(); return false; }
        if (err) err->Release();
        hr = dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out); code->Release();
        return SUCCEEDED(hr);
    };
    LARGE_INTEGER a, b, f; QueryPerformanceCounter(&a);
    if (!compile("forward", &g_csFwd) || !compile("resolve", &g_csRes)) return false;
    if (!compile("seamfix", &g_csSeam)) { Rel(g_csSeam); LOGW("fast aer: the seamless-edges pass did not compile - infill edges without it"); }
    QueryPerformanceCounter(&b); QueryPerformanceFrequency(&f);
    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = sizeof(Cb); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_cb)) || FAILED(dev->CreateSamplerState(&sd, &g_samp))) return false;
    g_failed = false;
    LOGI("fast aer: shaders ready (%.0f ms)", double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart));
    return true;
}

// ---- matrices: 4 x 4, row-major, column vectors (clip = M * [x y z 1])
void Mul(const double* a, const double* b, double* o) {
    double r[16];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { double s = 0; for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = s; }
    memcpy(o, r, sizeof(r));
}
bool Inv(const double* m, double* o) {
    double a[4][8];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { a[i][j] = m[i * 4 + j]; a[i][j + 4] = i == j ? 1.0 : 0.0; }
    for (int c = 0; c < 4; ++c) {
        int p = c; for (int r = c + 1; r < 4; ++r) if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
        if (fabs(a[p][c]) < 1e-300) return false;
        if (p != c) for (int j = 0; j < 8; ++j) std::swap(a[p][j], a[c][j]);
        const double d = a[c][c]; for (int j = 0; j < 8; ++j) a[c][j] /= d;
        for (int r = 0; r < 4; ++r) if (r != c) { const double f = a[r][c]; if (f != 0.0) for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j]; }
    }
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) o[i * 4 + j] = a[i][j + 4];
    return true;
}
void ToF(const double* m, float* o) { for (int i = 0; i < 16; ++i) o[i] = (float)m[i]; }
void Translate(double x, double y, double z, double* o) { const double t[16] = {1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0, 0, 0, 1}; memcpy(o, t, sizeof(t)); }
double Dot3(const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
void QuatMul(const double* a, const double* b, double* o) {   // (x, y, z, w)
    double r[4] = { a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1], a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                    a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3], a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2] };
    memcpy(o, r, sizeof(r));
}
void QuatMat(const double* q, double* m) {   // 3 x 3 row-major, column vectors
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    m[0] = 1 - 2 * (y * y + z * z); m[1] = 2 * (x * y - z * w);     m[2] = 2 * (x * z + y * w);
    m[3] = 2 * (x * y + z * w);     m[4] = 1 - 2 * (x * x + z * z); m[5] = 2 * (y * z - x * w);
    m[6] = 2 * (x * z - y * w);     m[7] = 2 * (y * z + x * w);     m[8] = 1 - 2 * (x * x + y * y);
}

struct View { double jit[16], unj[16], rd[9]; double cam[3]; double zx, zy; double p00, p11, jx, jy; };
// The frame's view from the game's own constants: camera-relative view-projection (with the jitter the frame was
// drawn with, and without), the camera's axes, the depth mapping.
bool MakeView(const float cam[3], const float vp[16], View& v) {
    double r[4][3]; for (int i = 0; i < 4; ++i) for (int j = 0; j < 3; ++j) r[i][j] = vp[i * 4 + j];
    const double fl = sqrt(Dot3(r[3], r[3])); if (fl < 0.5 || fl > 2.0) return false;
    double F[3] = { r[3][0] / fl, r[3][1] / fl, r[3][2] / fl };
    v.jx = Dot3(r[0], F); v.jy = Dot3(r[1], F);
    double R[3], U[3];
    for (int j = 0; j < 3; ++j) { R[j] = r[0][j] - v.jx * F[j]; U[j] = r[1][j] - v.jy * F[j]; }
    v.p00 = sqrt(Dot3(R, R)); v.p11 = sqrt(Dot3(U, U)); if (v.p00 < 1e-4 || v.p11 < 1e-4) return false;
    for (int j = 0; j < 3; ++j) { R[j] /= v.p00; U[j] /= v.p11; }
    const double c[3] = { cam[0], cam[1], cam[2] };
    v.zx = Dot3(r[2], F) / fl; v.zy = (double)vp[11] + Dot3(r[2], c);
    for (int i = 0; i < 3; ++i) v.cam[i] = c[i];
    // camera-relative: the camera sits at the origin, so only the depth row keeps a constant
    for (int i = 0; i < 4; ++i) { for (int j = 0; j < 3; ++j) v.jit[i * 4 + j] = r[i][j]; v.jit[i * 4 + 3] = 0; }
    v.jit[11] = v.zy;
    memcpy(v.unj, v.jit, sizeof(v.jit));
    if (g_symmetricFov) for (int j = 0; j < 3; ++j) { v.unj[j] = v.p00 * R[j]; v.unj[4 + j] = v.p11 * U[j]; }   // centred frustum: what is left along the view axis is the jitter
    // camera axes as columns: right, up, back (the game's view space has OpenXR's axes)
    for (int i = 0; i < 3; ++i) { v.rd[i * 3 + 0] = R[i]; v.rd[i * 3 + 1] = U[i]; v.rd[i * 3 + 2] = -F[i]; }
    return true;
}

ID3D11ShaderResourceView* ColourSrv(Eye& e, ID3D11Texture2D* t) {
    if (e.colTex != t || !e.colSrv) { Rel(e.colSrv); e.colTex = t; if (FAILED(g_dev->CreateShaderResourceView(t, nullptr, &e.colSrv))) e.colSrv = nullptr; }
    return e.colSrv;
}

} // namespace

// Render thread (XrOnPresent, alternate-eye frame). `drawn` = this frame's picture of eye E without UI (the caller's
// own copy, kept until that eye is drawn again), `otherLast` = the other eye's own last drawn picture. On success *out
// = the other eye rebuilt for this frame (valid until the next call).
bool FastAerReconstruct(ID3D11Device* dev, ID3D11DeviceContext* c, ID3D11Texture2D* drawn, ID3D11Texture2D* otherLast, int E, const HeadFrame& hf, ID3D11Texture2D** out) {
    *out = nullptr;
    if (!Init(dev)) return false;
    LARGE_INTEGER t0; QueryPerformanceCounter(&t0);
    const int O = E ^ 1; ++g_call;
    float camF[3], vpF[16];
    if (!D12FrameView(camF, vpF)) { s_noView++; return false; }
    ID3D11Texture2D* dShared = nullptr; unsigned dw = 0, dh = 0; int decode = 0;
    if (!D12DepthTake(&dShared, &dw, &dh, &decode)) { s_noDepth++; return false; }
    View v; if (!MakeView(camF, vpF, v)) { s_noView++; return false; }
    D3D11_TEXTURE2D_DESC fd{}; drawn->GetDesc(&fd);
    D3D11_TEXTURE2D_DESC sd{}; dShared->GetDesc(&sd);
    Eye& ed = g_eye[E]; Eye& eo = g_eye[O];
    if (!MakeTex(ed.depth, dw, dh, sd.Format, false, E ? "right eye depth" : "left eye depth") ||
        !MakeTex(g_nearest, fd.Width, fd.Height, DXGI_FORMAT_R32_UINT, true, "nearest-distance map") ||
        !MakeTex(g_result, fd.Width, fd.Height, DXGI_FORMAT_R8G8B8A8_UNORM, true, "rebuilt eye")) return false;
    if (fd.Format != DXGI_FORMAT_R8G8B8A8_UNORM) { static bool said = false; if (!said) { said = true; LOGW("fast aer: eye picture format %d is not handled (only R8G8B8A8_UNORM)", (int)fd.Format); } return false; }
    c->CopyResource(ed.depth.t, dShared);
    ID3D11ShaderResourceView* sceneSrv = ColourSrv(ed, drawn); if (!sceneSrv) return false;

    // the other eye's view for this frame: the drawn eye's, moved by the headset's own eye-to-eye transform
    const XrPosef& pd = hf.eyePose[E]; const XrPosef& po = hf.eyePose[O];
    const double qd[4] = { pd.orientation.x, pd.orientation.y, pd.orientation.z, pd.orientation.w }, qo[4] = { po.orientation.x, po.orientation.y, po.orientation.z, po.orientation.w };
    const double qdc[4] = { -qd[0], -qd[1], -qd[2], qd[3] };
    double qrel[4]; QuatMul(qdc, qo, qrel);
    double rrel[9], rdc[9]; QuatMat(qrel, rrel); QuatMat(qdc, rdc);
    const double s = (double)g_headWorldScale * (double)g_config.worldScale;
    const double dp[3] = { ((double)po.position.x - pd.position.x) * s, ((double)po.position.y - pd.position.y) * s, ((double)po.position.z - pd.position.z) * s };
    double trel[3]; for (int i = 0; i < 3; ++i) trel[i] = rdc[i * 3] * dp[0] + rdc[i * 3 + 1] * dp[1] + rdc[i * 3 + 2] * dp[2];
    // X = [Rd Rrel^T Rd^T | -Rd Rrel^T trel]
    double a[9], lin[9];
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { double x = 0; for (int k = 0; k < 3; ++k) x += v.rd[i * 3 + k] * rrel[j * 3 + k]; a[i * 3 + j] = x; }   // Rd Rrel^T
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) { double x = 0; for (int k = 0; k < 3; ++k) x += a[i * 3 + k] * v.rd[j * 3 + k]; lin[i * 3 + j] = x; }
    double X[16] = {};
    for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) X[i * 4 + j] = lin[i * 3 + j]; X[i * 4 + 3] = -(a[i * 3] * trel[0] + a[i * 3 + 1] * trel[1] + a[i * 3 + 2] * trel[2]); }
    X[15] = 1;
    double vpO[16], inv[16], m[16];
    Mul(v.unj, X, vpO);
    Cb cb{};
    if (!Inv(v.unj, inv)) return false; Mul(vpO, inv, m); ToF(m, cb.depthToOther);
    double invO[16]; if (!Inv(vpO, invO)) return false;
    Mul(v.unj, invO, m); ToF(m, cb.otherToDrawn);
    // the other eye's own last real frame: usable when it was drawn the frame before, at this size
    D3D11_TEXTURE2D_DESC od{}; if (otherLast) otherLast->GetDesc(&od);
    const ULONGLONG now = GetTickCount64();
    bool hist = g_aerHistory && otherLast && eo.ok && eo.call + 1 == g_call && now - eo.tick < 250 && eo.cw == fd.Width && eo.ch == fd.Height &&
                od.Width == fd.Width && od.Height == fd.Height && od.Format == fd.Format && eo.depth.t;
    ID3D11ShaderResourceView* histSrv = hist ? ColourSrv(eo, otherLast) : nullptr; if (!histSrv) hist = false;
    if (hist) {
        double T[16], toH[16], invH[16];
        Translate(v.cam[0] - eo.cam[0], v.cam[1] - eo.cam[1], v.cam[2] - eo.cam[2], T);
        Mul(eo.vp, T, toH); Mul(toH, invO, m); ToF(m, cb.otherToHist);
        if (Inv(m, invH)) ToF(invH, cb.histToOther); else hist = false;
    }
    if (hist) s_hist++;
    cb.dSize[0] = (float)dw; cb.dSize[1] = (float)dh; cb.dSize[2] = 1.f / dw; cb.dSize[3] = 1.f / dh;
    cb.oSize[0] = (float)fd.Width; cb.oSize[1] = (float)fd.Height; cb.oSize[2] = 1.f / fd.Width; cb.oSize[3] = 1.f / fd.Height;
    cb.zd[0] = (float)v.zx; cb.zd[1] = (float)v.zy; cb.zd[2] = (float)decode;
    float reach = g_aerReach * fd.Width / 1920.f; if (reach < 8) reach = 8; if (reach > 512) reach = 512;
    cb.zo[0] = (float)v.zx; cb.zo[1] = (float)v.zy; cb.zo[2] = reach; cb.zo[3] = hist ? 1.f : 0.f;
    cb.zh[0] = (float)eo.zx; cb.zh[1] = (float)eo.zy; cb.zh[2] = (float)eo.decode;
    cb.opt[0] = (float)g_aerDebug; cb.opt[1] = (float)eo.depth.w; cb.opt[2] = (float)eo.depth.h;
    // seam band (picture pixels): 1; with a smaller, jittered depth (an upscaler) its edge mix is several pixels wide: 4 depth cells
    { float band = dw * 100 < fd.Width * 97 ? 4.f * fd.Width / dw : 1.f; cb.opt[3] = band > 5.f ? 5.f : band; }
    c->UpdateSubresource(g_cb, 0, nullptr, &cb, 0, 0);

    const UINT none[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
    Stamp(c, 0);
    c->ClearUnorderedAccessViewUint(g_nearest.uav, none);
    ID3D11ShaderResourceView* nsr[5] = {}; ID3D11UnorderedAccessView* nua[1] = {};
    c->CSSetConstantBuffers(0, 1, &g_cb); c->CSSetSamplers(0, 1, &g_samp);
    c->CSSetShader(g_csFwd, nullptr, 0);
    { ID3D11ShaderResourceView* fi[2] = { ed.depth.srv, sceneSrv }; c->CSSetShaderResources(0, 2, fi); } c->CSSetUnorderedAccessViews(0, 1, &g_nearest.uav, nullptr);
    c->Dispatch((fd.Width + 7) / 8, (fd.Height + 7) / 8, 1);
    c->CSSetUnorderedAccessViews(0, 1, nua, nullptr); c->CSSetShaderResources(0, 2, nsr);
    Stamp(c, 1);
    c->CSSetShader(g_csRes, nullptr, 0);
    ID3D11ShaderResourceView* in[5] = { g_nearest.srv, sceneSrv, hist ? histSrv : nullptr, hist ? eo.depth.srv : nullptr, ed.depth.srv };
    c->CSSetShaderResources(0, 5, in); c->CSSetUnorderedAccessViews(0, 1, &g_result.uav, nullptr);
    c->Dispatch((fd.Width + 7) / 8, (fd.Height + 7) / 8, 1);
    Stamp(c, 2);
    if (g_aerSeamless && g_csSeam) { c->CSSetShader(g_csSeam, nullptr, 0); c->Dispatch((fd.Width + 7) / 8, (fd.Height + 7) / 8, 1); s_seam++; }   // seamless edges: its own pass, same bindings
    Stamp(c, 3);
    c->CSSetUnorderedAccessViews(0, 1, nua, nullptr); c->CSSetShaderResources(0, 5, nsr); c->CSSetShader(nullptr, nullptr, 0);

    // this frame becomes the drawn eye's history
    memcpy(ed.vp, v.unj, sizeof(ed.vp)); memcpy(ed.cam, v.cam, sizeof(ed.cam)); ed.zx = v.zx; ed.zy = v.zy; ed.decode = decode;
    ed.call = g_call; ed.tick = now; ed.ok = true; ed.cw = fd.Width; ed.ch = fd.Height;
    *out = g_result.t;
    {   static int said = 0;
        if (said < 4 || (g_call % 3000) == 0) { said++;
            LOGI("fast aer: eye %d drawn %ux%u, depth %ux%u (%s) | projection %.4f x %.4f, along the view axis %.5f %.5f (jitter), depth = %.6f + %.6f / distance | eye to eye %.4f %.4f %.4f game units (x %.2f) | camera %.2f %.2f %.2f | own last frame %s",
                 E, fd.Width, fd.Height, dw, dh, decode == 0 ? "float" : decode == 1 ? "24-bit" : "16-bit", v.p00, v.p11, v.jx, v.jy, v.zx, v.zy, trel[0], trel[1], trel[2], s, v.cam[0], v.cam[1], v.cam[2], hist ? "used" : "not usable"); } }
    s_made++;
    LARGE_INTEGER t1, f; QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f); s_cpuMs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
    return true;
}
// Recording thread, the upscaler's evaluate of an alternate-eye frame (dx12_probe.cpp): the matrices that take a
// pixel of the frame being recorded (uv, depth) to its place in the game's previous frame (the OTHER eye's) and in
// this eye's own previous frame (two frames back) - for the per-eye motion vectors (dx12_fovdlss.cpp).
bool D12ViewRecording(float cam[3], float vp[16]);
bool AerMvMatrices(int eye, float toGame[16], float toEye[16]) {
    struct Rec { View v; uint64_t seq = 0; ULONGLONG tick = 0; bool ok = false; };
    static Rec rec[2]; static uint64_t seq = 0; static std::mutex mu;
    float camF[3], vpF[16];
    std::lock_guard<std::mutex> l(mu);
    ++seq; eye &= 1;
    View v;
    if (!D12ViewRecording(camF, vpF) || !MakeView(camF, vpF, v)) { rec[eye].ok = false; return false; }
    const ULONGLONG now = GetTickCount64();
    const Rec& own = rec[eye]; const Rec& other = rec[eye ^ 1];
    bool ok = own.ok && other.ok && other.seq + 1 == seq && own.seq + 2 == seq && now - own.tick < 300;
    if (ok) {
        double inv[16], T[16], m[16];
        ok = Inv(v.unj, inv);
        if (ok) {
            Translate(v.cam[0] - other.v.cam[0], v.cam[1] - other.v.cam[1], v.cam[2] - other.v.cam[2], T); Mul(other.v.unj, T, m); Mul(m, inv, m); ToF(m, toGame);
            Translate(v.cam[0] - own.v.cam[0], v.cam[1] - own.v.cam[1], v.cam[2] - own.v.cam[2], T); Mul(own.v.unj, T, m); Mul(m, inv, m); ToF(m, toEye);
        }
    }
    rec[eye].v = v; rec[eye].seq = seq; rec[eye].tick = now; rec[eye].ok = true;
    return ok;
}
void FastAerReset() { g_eye[0].ok = g_eye[1].ok = false; }
void FastAerReport() {
    const uint64_t n = s_made.exchange(0), nv = s_noView.exchange(0), nd = s_noDepth.exchange(0), h = s_hist.exchange(0);
    if (!n && !nv && !nd) return;
    const uint64_t sm = s_seam.exchange(0); const double gn = s_gpuN ? (double)s_gpuN : 1.0;
    LOGI("fast aer: %llu eyes rebuilt (%llu with the eye's own last frame, %llu with the seamless-edges pass), %.2f ms on the render thread each | GPU: forward %.2f ms, resolve %.2f ms, seamless edges %.2f ms (%llu samples) | not rebuilt: %llu no view, %llu no depth",
         (unsigned long long)n, (unsigned long long)h, (unsigned long long)sm, n ? s_cpuMs / n : 0.0, s_gpuMs[0] / gn, s_gpuMs[1] / gn, s_gpuMs[2] / gn, (unsigned long long)s_gpuN,
         (unsigned long long)nv, (unsigned long long)nd);
    s_cpuMs = 0; s_gpuMs[0] = s_gpuMs[1] = s_gpuMs[2] = 0; s_gpuN = 0;
}

} // namespace so6vr
