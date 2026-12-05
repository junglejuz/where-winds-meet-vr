// Foveated rendering with NVIDIA Variable Rate Shading (D3D11, through NVAPI without the SDK lib).
//
// A shading-rate image (R8_UINT, one texel per 16x16 pixel tile) per eye picks one of three rates from a small
// per-viewport table: 0 = full rate (centre), 1 = mid ring, 2 = outer ring. It is bound while the game renders
// its scene passes (render target at the eye render width with a depth buffer: G-buffer, forward, sky) and
// unbound for everything else (post-processing, shadow maps, UI, our own blits). Pass 1 (left eye) and the
// replay (right eye) each get their own pattern, centred on that eye's optical axis.
// Based on GranblueVR's vrs.cpp (see vr-mod-toolkit.md); IDs and struct layouts from the public NVAPI headers.
#include "vrs.h"
#include "config.h"
#include "log.h"
#include "render_res.h"
#include "native_stereo.h"
#include "xr_runtime.h"
#include <windows.h>
#include <d3d11.h>
#include <cmath>
#include <vector>
#include <cstring>
#include <atomic>
#include <unordered_map>

namespace so6vr {
namespace {

// ---- NVAPI subset ----
using NvAPI_Status = int;
constexpr NvAPI_Status NVAPI_OK = 0;
using PFN_QueryInterface = void* (__cdecl*)(unsigned);
using PFN_Initialize = NvAPI_Status (__cdecl*)();

enum NvPixelShadingRate : int {
    NV_PSR_NULL = 0, NV_PSR_16X, NV_PSR_8X, NV_PSR_4X, NV_PSR_2X, NV_PSR_1X_PER_PIXEL,
    NV_PSR_1X_PER_2X1, NV_PSR_1X_PER_1X2, NV_PSR_1X_PER_2X2, NV_PSR_1X_PER_4X2, NV_PSR_1X_PER_2X4, NV_PSR_1X_PER_4X4,
};
struct NvViewportShadingRateDesc {          // NV_D3D11_VIEWPORT_SHADING_RATE_DESC_V1
    bool enableVariablePixelShadingRate;
    NvPixelShadingRate shadingRateTable[16];
};
struct NvViewportsShadingRateDesc {         // NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_V1
    unsigned version;
    unsigned numViewports;
    NvViewportShadingRateDesc* pViewports;
};
struct NvShadingRateResourceViewDesc {      // NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_V1
    unsigned version;
    DXGI_FORMAT Format;
    unsigned ViewDimension;                 // NV_SRRV_DIMENSION_TEXTURE2D = 4
    unsigned MipSlice, pad0, pad1;          // union { Texture2D { MipSlice }, Texture2DArray { 3 x u32 } }
};
struct ID3D11NvShadingRateResourceView;     // IUnknown-derived
using PFN_CreateSRRV = NvAPI_Status (__cdecl*)(ID3D11Device*, ID3D11Resource*, NvShadingRateResourceViewDesc*, ID3D11NvShadingRateResourceView**);
using PFN_SetSRRV = NvAPI_Status (__cdecl*)(IUnknown*, ID3D11NvShadingRateResourceView*);
using PFN_SetRates = NvAPI_Status (__cdecl*)(IUnknown*, NvViewportsShadingRateDesc*);

PFN_CreateSRRV p_CreateSRRV = nullptr;
PFN_SetSRRV p_SetSRRV = nullptr;
PFN_SetRates p_SetRates = nullptr;
bool g_nvTried = false, g_nvOk = false;

bool InitNvapi() {
    if (g_nvTried) return g_nvOk;
    g_nvTried = true;
    HMODULE m = LoadLibraryW(L"nvapi64.dll");
    if (!m) { LOGI("foveated rendering: nvapi64.dll not found (not an NVIDIA GPU?) - off"); return false; }
    auto qi = (PFN_QueryInterface)GetProcAddress(m, "nvapi_QueryInterface");
    if (!qi) { LOGW("foveated rendering: nvapi_QueryInterface missing - off"); return false; }
    auto init = (PFN_Initialize)qi(0x0150e828);
    p_CreateSRRV = (PFN_CreateSRRV)qi(0x99ca2dff);
    p_SetSRRV = (PFN_SetSRRV)qi(0x1b0c2f83);
    p_SetRates = (PFN_SetRates)qi(0x34f7938f);
    if (!init || !p_CreateSRRV || !p_SetSRRV || !p_SetRates) { LOGW("foveated rendering: NVAPI VRS entry points missing - off"); return false; }
    NvAPI_Status s = init();
    if (s != NVAPI_OK) { LOGW("foveated rendering: NvAPI_Initialize failed (%d) - off", s); return false; }
    g_nvOk = true;
    LOGI("foveated rendering: NVAPI VRS available");
    return true;
}

// ---- patterns ----
struct EyePattern {
    ID3D11Texture2D* tex = nullptr;
    ID3D11NvShadingRateResourceView* srrv = nullptr;
    UINT tw = 0, th = 0;
    float key[8] = {};                       // inputs the current contents were built from
};
EyePattern g_eye[2];
bool g_bound = false;                        // VRS currently enabled on the immediate context
int g_boundEye = -1;
bool g_failed = false;
unsigned long long g_sceneBinds = 0, g_otherBinds = 0, g_eyeBinds[2] = {};

template <class T> void Rel(T*& p) { if (p) { reinterpret_cast<IUnknown*>(p)->Release(); p = nullptr; } }

void RatesFor(int strength, NvPixelShadingRate& mid, NvPixelShadingRate& outer) {
    switch (strength) {
    case 0:  mid = NV_PSR_1X_PER_2X1; outer = NV_PSR_1X_PER_2X2; break;   // Low
    case 2:  mid = NV_PSR_1X_PER_2X2; outer = NV_PSR_1X_PER_4X4; break;   // High
    default: mid = NV_PSR_1X_PER_2X2; outer = NV_PSR_1X_PER_4X2; break;   // Medium
    }
}

void SetRates(ID3D11DeviceContext* ctx, bool on) {
    NvViewportShadingRateDesc vp[16];
    NvPixelShadingRate mid, outer; RatesFor(g_config.foveationStrength, mid, outer);
    for (auto& v : vp) {
        v.enableVariablePixelShadingRate = on;
        for (auto& r : v.shadingRateTable) r = NV_PSR_1X_PER_PIXEL;
        v.shadingRateTable[1] = mid;
        v.shadingRateTable[2] = outer;
    }
    NvViewportsShadingRateDesc d{};
    d.version = sizeof(NvViewportsShadingRateDesc) | (1u << 16);
    d.numViewports = 16;
    d.pViewports = vp;
    NvAPI_Status s = p_SetRates(ctx, &d);
    static int errs = 0;
    if (s != NVAPI_OK && errs++ < 3) LOGW("foveated rendering: RSSetViewportsPixelShadingRates failed (%d)", s);
}

// Builds or refreshes eye e's pattern for a w x h render target. Centre = the eye's optical axis in the image.
bool EnsurePattern(ID3D11DeviceContext* ctx, int e, UINT w, UINT h) {
    EyePattern& p = g_eye[e];
    float t[4];
    float cx = 0.5f, cy = 0.5f, aspect = float(w) / float(h ? h : 1);
    const float tw0 = float((w + 15) / 16), th0 = float((h + 15) / 16);
    if (NativeEyeFov(e, t) && t[1] > t[0] && t[2] > t[3]) {
        float gx = 0.0f, gy = 0.0f;
        if (g_config.foveation == 2 && XrGazeTangents(gx, gy)) {
            // Keep the sharp area fully inside the image, then snap to whole tiles to avoid needless uploads.
            gx = std::fmin(std::fmax(gx, t[0] * 0.8f), t[1] * 0.8f);
            gy = std::fmin(std::fmax(gy, t[3] * 0.8f), t[2] * 0.8f);
        }
        cx = (gx - t[0]) / (t[1] - t[0]);
        cy = (t[2] - gy) / (t[2] - t[3]);
        cx = std::floor(cx * tw0 + 0.5f) / tw0;
        cy = std::floor(cy * th0 + 0.5f) / th0;
        aspect = (t[1] - t[0]) / (t[2] - t[3]);   // tangent-space aspect, so the rings are round in angle
    }
    float key[8] = {float(w), float(h), cx, cy, g_config.foveationInner, g_config.foveationOuter, aspect, 0};
    UINT tw = (w + 15) / 16, th = (h + 15) / 16;
    if (p.tex && p.tw == tw && p.th == th && memcmp(key, p.key, sizeof(key)) == 0) return true;
    ID3D11Device* dev = nullptr; ctx->GetDevice(&dev);
    if (!dev) return false;
    if (!p.tex || p.tw != tw || p.th != th) {
        Rel(p.srrv); Rel(p.tex);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = tw; d.Height = th; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8_UINT;
        d.SampleDesc = {1, 0}; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &p.tex));
        if (ok) {
            NvShadingRateResourceViewDesc v{};
            v.version = sizeof(NvShadingRateResourceViewDesc) | (1u << 16);
            v.Format = DXGI_FORMAT_R8_UINT; v.ViewDimension = 4; v.MipSlice = 0;
            NvAPI_Status s = p_CreateSRRV(dev, p.tex, &v, &p.srrv);
            if (s != NVAPI_OK || !p.srrv) { LOGW("foveated rendering: CreateShadingRateResourceView failed (%d) - off", s); ok = false; }
        }
        if (!ok) { Rel(p.srrv); Rel(p.tex); dev->Release(); g_failed = true; return false; }
        p.tw = tw; p.th = th;
    }
    dev->Release();
    // Ring distance in tangent space, normalised so 1.0 = the image's half-width.
    std::vector<uint8_t> px(size_t(tw) * th);
    float inner = g_config.foveationInner, outer = g_config.foveationOuter;
    if (outer < inner) outer = inner;
    for (UINT y = 0; y < th; ++y)
        for (UINT x = 0; x < tw; ++x) {
            float u = (x + 0.5f) * 16.0f / w, v = (y + 0.5f) * 16.0f / h;
            float dx = (u - cx) * 2.0f, dy = (v - cy) * 2.0f / aspect;
            float r = std::sqrt(dx * dx + dy * dy);
            px[size_t(y) * tw + x] = r < inner ? 0 : (r < outer ? 1 : 2);
        }
    ctx->UpdateSubresource(p.tex, 0, nullptr, px.data(), tw, 0);
    memcpy(p.key, key, sizeof(key));
    static unsigned uploads = 0, perEye[2] = {};
    ++uploads;
    if (++perEye[e] <= 3 || uploads % 3000 == 0) LOGI("foveated rendering: eye %d pattern %ux%u tiles, centre (%.3f, %.3f), rings %.2f / %.2f, strength %d (upload %u)",
         e, tw, th, cx, cy, inner, outer, g_config.foveationStrength, uploads);
    return true;
}

void Unbind(ID3D11DeviceContext* ctx) {
    if (!g_bound) return;
    SetRates(ctx, false);
    p_SetSRRV(ctx, nullptr);
    g_bound = false; g_boundEye = -1;
}

} // namespace

void VrsOnSetRT(ID3D11DeviceContext* ctx, ID3D11Resource* rt0, ID3D11DepthStencilView* dsv) {
    if (!ctx) return;
    bool want = g_config.foveation != 0 && !g_failed && g_config.activeMode != Config::Flat;
    if (!want) { if (g_bound) Unbind(ctx); return; }
    if (!InitNvapi()) { g_failed = true; return; }
    // Scene pass: RT0 at the eye render size, with a depth buffer.
    bool scene = false;
    UINT w = 0, h = 0;
    if (rt0 && dsv) {
        D3D11_RESOURCE_DIMENSION dim; rt0->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(rt0)->GetDesc(&d);
            uint32_t rw = 0, rh = 0; RenderResCurrent(rw, rh);
            scene = rw && d.Width == rw && d.Height == rh && d.SampleDesc.Count == 1;
            w = d.Width; h = d.Height;
        }
    }
    if (!scene) { g_otherBinds++; Unbind(ctx); return; }
    g_sceneBinds++;
    int e = NativeInReplay() ? 1 : 0;
    if (!EnsurePattern(ctx, e, w, h)) { Unbind(ctx); return; }
    if (g_bound && g_boundEye == e) return;
    g_eyeBinds[e]++;
    p_SetSRRV(ctx, g_eye[e].srrv);
    SetRates(ctx, true);
    g_bound = true; g_boundEye = e;
}

// ---- deferred contexts (Where Winds Meet records its scene passes on worker threads) ----
// One pattern for both eyes: the picture is drawn with a frustum that is symmetric about the eye's optical axis
// (the headset's off-centre part is cut out afterwards), so the centre is the middle of the picture, moved by
// the gaze when eye tracking is used. The recorded lists run once for the left eye and are replayed for the
// right eye - they carry the same pattern view; its contents are refreshed here, once per frame.
namespace {
EyePattern g_shared;
std::atomic<ID3D11NvShadingRateResourceView*> g_sharedSrrv{nullptr};
std::atomic<uint32_t> g_sceneW{0}, g_sceneH{0};
thread_local std::unordered_map<ID3D11DeviceContext*, bool> t_defBound;
std::atomic<unsigned long long> g_defScene{0}, g_defOther{0}, g_defLists{0};
std::atomic<int> g_defErr{0};
}
void VrsFrame(ID3D11DeviceContext* imm, uint32_t sceneW, uint32_t sceneH, float p00, float p11) {
    bool want = g_config.foveation != 0 && !g_failed && g_config.activeMode != Config::Flat && sceneW >= 256 && sceneH >= 256 && p00 > 0.01f && p11 > 0.01f;
    if (!want || !InitNvapi()) { if (want) g_failed = true; g_sharedSrrv = nullptr; return; }
    EyePattern& p = g_shared;
    float gx = 0, gy = 0, cx = 0.5f, cy = 0.5f;
    const float tw0 = float((sceneW + 15) / 16), th0 = float((sceneH + 15) / 16);
    if (g_config.foveation == 2 && XrGazeTangents(gx, gy)) {
        cx = 0.5f + 0.5f * gx * p00; cy = 0.5f - 0.5f * gy * p11;
        cx = std::fmin(std::fmax(cx, 0.1f), 0.9f); cy = std::fmin(std::fmax(cy, 0.1f), 0.9f);
        cx = std::floor(cx * tw0 + 0.5f) / tw0; cy = std::floor(cy * th0 + 0.5f) / th0;   // whole tiles: fewer uploads
    }
    const float aspect = p11 / p00;   // tangent-space width / height, so the rings are round in angle
    float key[8] = {float(sceneW), float(sceneH), cx, cy, g_config.foveationInner, g_config.foveationOuter, aspect, 0};
    UINT tw = (sceneW + 15) / 16, th = (sceneH + 15) / 16;
    if (p.tex && p.tw == tw && p.th == th && memcmp(key, p.key, sizeof(key)) == 0) { g_sceneW = sceneW; g_sceneH = sceneH; g_sharedSrrv = p.srrv; return; }
    ID3D11Device* dev = nullptr; imm->GetDevice(&dev);
    if (!dev) return;
    if (!p.tex || p.tw != tw || p.th != th) {
        // the old view may still be referenced by lists recorded for this frame: keep it alive (a few bytes, rare)
        g_sharedSrrv = nullptr; p.srrv = nullptr; p.tex = nullptr;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = tw; d.Height = th; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8_UINT;
        d.SampleDesc = {1, 0}; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bool ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &p.tex));
        if (ok) {
            NvShadingRateResourceViewDesc v{};
            v.version = sizeof(NvShadingRateResourceViewDesc) | (1u << 16);
            v.Format = DXGI_FORMAT_R8_UINT; v.ViewDimension = 4; v.MipSlice = 0;
            NvAPI_Status st = p_CreateSRRV(dev, p.tex, &v, &p.srrv);
            if (st != NVAPI_OK || !p.srrv) { LOGW("foveated rendering: CreateShadingRateResourceView failed (%d) - off", st); ok = false; }
        }
        if (!ok) { p.srrv = nullptr; p.tex = nullptr; dev->Release(); g_failed = true; return; }
        p.tw = tw; p.th = th;
    }
    dev->Release();
    std::vector<uint8_t> px(size_t(tw) * th);
    float inner = g_config.foveationInner, outer = g_config.foveationOuter;
    if (outer < inner) outer = inner;
    for (UINT y = 0; y < th; ++y)
        for (UINT x = 0; x < tw; ++x) {
            float u = (x + 0.5f) * 16.0f / sceneW, v = (y + 0.5f) * 16.0f / sceneH;
            float dx = (u - cx) * 2.0f, dy = (v - cy) * 2.0f / aspect;
            float r = std::sqrt(dx * dx + dy * dy);
            px[size_t(y) * tw + x] = r < inner ? 0 : (r < outer ? 1 : 2);
        }
    imm->UpdateSubresource(p.tex, 0, nullptr, px.data(), tw, 0);
    memcpy(p.key, key, sizeof(key));
    static unsigned uploads = 0;
    if (++uploads <= 3 || uploads % 3000 == 0) LOGI("foveated rendering: pattern %ux%u tiles for %ux%u, centre (%.3f, %.3f), rings %.2f / %.2f, strength %d (upload %u)", tw, th, sceneW, sceneH, cx, cy, inner, outer, g_config.foveationStrength, uploads);
    g_sceneW = sceneW; g_sceneH = sceneH; g_sharedSrrv = p.srrv;
}
static void DefUnbind(ID3D11DeviceContext* c) {
    NvViewportShadingRateDesc vp[16];
    for (auto& v : vp) { v.enableVariablePixelShadingRate = false; for (auto& r : v.shadingRateTable) r = NV_PSR_1X_PER_PIXEL; }
    NvViewportsShadingRateDesc d{}; d.version = sizeof(NvViewportsShadingRateDesc) | (1u << 16); d.numViewports = 16; d.pViewports = vp;
    p_SetRates(c, &d); p_SetSRRV(c, nullptr);
}
void VrsOnDefSetRT(ID3D11DeviceContext* c, ID3D11Resource* rt0, ID3D11DepthStencilView* dsv) {
    if (g_config.foveationPath != 2) return;   // recording-context path: crashed the game on an RTX 5090 the moment it was switched on (0.9.26)
    ID3D11NvShadingRateResourceView* srrv = g_sharedSrrv.load();
    auto it = t_defBound.find(c);
    bool bound = it != t_defBound.end() && it->second;
    bool scene = false;
    if (srrv && rt0 && dsv) {
        D3D11_RESOURCE_DIMENSION dim; rt0->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(rt0)->GetDesc(&d);
            scene = d.Width == g_sceneW.load() && d.Height == g_sceneH.load() && d.SampleDesc.Count == 1;
        }
    }
    if (!scene) { if (bound) { DefUnbind(c); t_defBound[c] = false; } if (srrv) g_defOther++; return; }
    g_defScene++;
    if (bound) return;
    NvAPI_Status s1 = p_SetSRRV(c, srrv);
    NvViewportShadingRateDesc vp[16];
    NvPixelShadingRate mid, outer; RatesFor(g_config.foveationStrength, mid, outer);
    for (auto& v : vp) { v.enableVariablePixelShadingRate = true; for (auto& r : v.shadingRateTable) r = NV_PSR_1X_PER_PIXEL; v.shadingRateTable[1] = mid; v.shadingRateTable[2] = outer; }
    NvViewportsShadingRateDesc d{}; d.version = sizeof(NvViewportsShadingRateDesc) | (1u << 16); d.numViewports = 16; d.pViewports = vp;
    NvAPI_Status s2 = p_SetRates(c, &d);
    if ((s1 != NVAPI_OK || s2 != NVAPI_OK) && g_defErr.fetch_add(1) < 3) LOGW("foveated rendering: on a deferred context SetShadingRateResourceView returned %d, SetViewportsPixelShadingRates %d", s1, s2);
    t_defBound[c] = true;
}
// Immediate-context path: foveation is switched on the immediate context around the execution of a recorded
// list whose colour passes are all scene passes (target of the scene size with a depth buffer).
bool VrsSceneSize(unsigned& w, unsigned& h) { w = g_sceneW.load(); h = g_sceneH.load(); return g_sharedSrrv.load() != nullptr && g_config.foveationPath == 1; }
void VrsImmList(ID3D11DeviceContext* imm, bool sceneList) {
    ID3D11NvShadingRateResourceView* srrv = g_sharedSrrv.load();
    if (!sceneList || !srrv || g_config.foveationPath != 1) { if (g_bound) Unbind(imm); return; }
    g_defScene++;
    if (g_bound) return;
    NvAPI_Status s1 = p_SetSRRV(imm, srrv);
    SetRates(imm, true);
    if (s1 != NVAPI_OK && g_defErr.fetch_add(1) < 3) LOGW("foveated rendering: SetShadingRateResourceView returned %d", s1);
    g_bound = true; g_boundEye = 0;
}
void VrsOnDefFinish(ID3D11DeviceContext* c) {
    auto it = t_defBound.find(c);
    if (it == t_defBound.end()) return;
    if (it->second) { DefUnbind(c); g_defLists++; }
    t_defBound.erase(it);
}

void VrsEndOfFrame(ID3D11DeviceContext* ctx) {
    if (ctx && g_bound) Unbind(ctx);
    static unsigned frames = 0;
    if (g_config.statsIntervalSec > 0 && ++frames % 1800 == 300)
        LOGI("foveated rendering: %s, scene binds %llu (pattern binds left %llu, right %llu), other binds %llu",
             g_config.foveation ? (g_failed ? "FAILED" : "on") : "off", g_sceneBinds, g_eyeBinds[0], g_eyeBinds[1], g_otherBinds);
    if (g_config.foveation && g_config.statsIntervalSec > 0 && frames % 600 == 100)
        LOGI("foveated rendering (recorded lists): %llu scene binds, %llu other binds, %llu lists with foveation, %d errors, scene size %ux%u",
             g_defScene.exchange(0), g_defOther.exchange(0), g_defLists.exchange(0), g_defErr.load(), g_sceneW.load(), g_sceneH.load());
}

} // namespace so6vr
